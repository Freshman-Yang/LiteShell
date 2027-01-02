#include "os/pch.h"
#include "modules/file_manager/FileManagerModule.h"
#include "os/system/DriveStorageUtils.h"

#include "common/Constants.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/TextureResourcePool.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/ShellHooks.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/OleDragDropEngine.h"
#include "shell_view/PinnedItemsManager.h"

#include "modules/file_manager/DualTrackSearchEngine.h"
#include "modules/file_manager/FileExplorerWindow.h"
#include "modules/file_manager/FileManagerStateStore.h"
#include "modules/file_manager/PreviewPaneHost.h"
#include "modules/file_manager/RecycleBinView.h"
#include "modules/file_manager/ThisPcDrivesView.h"
#include "shell_view/ThisPcNamespaceManager.h"
#include "shell_view/PortableDeviceManager.h"

#include <cwctype>
#include <dwmapi.h>
#include <exdisp.h>
#include <shlguid.h>
#include <tlhelp32.h>

namespace liteshell::modules {

namespace {

using namespace liteshell::modules::file_manager;

// ============================================================================
// Lightweight Zero-Idle-VRAM Tab Drag Ghost Capsule Window
// ============================================================================

class TabDragGhostWindow final : private os::Win32Window {
public:
    inline static constexpr wchar_t kGhostWindowClass[] = L"LiteShell_TabDragGhostWnd";
    inline static constexpr float kGhostWidthDip = TabBarController::kTabMaxWidthDip;
    inline static constexpr float kGhostHeightDip =
        TabBarController::kTabBarHeightDip - TabBarController::kTabTopMarginDip;

    TabDragGhostWindow() = default;
    ~TabDragGhostWindow() noexcept override {
        Shutdown();
    }

    void Initialize(
        core::RenderEngine* render_engine,
        core::BrushAndFontCache* brush_cache,
        core::ThemeManager* theme_manager) noexcept {
        render_engine_ = render_engine;
        brush_cache_ = brush_cache;
        theme_manager_ = theme_manager;
    }

    void Shutdown() noexcept {
        surface_.Shutdown();
        Destroy();
        visible_ = false;
        material_applied_ = false;
    }

    [[nodiscard]] HWND GetGhostHwnd() const noexcept {
        return GetHwnd();
    }

    void OnThemeChanged() noexcept {
        material_applied_ = false;
        if (visible_ && IsValid()) {
            ApplyGhostMaterial();
            RenderGhost();
        }
    }

    void OnDeviceLostRecovered() noexcept {
        if (visible_ && surface_.IsValid()) {
            (void)surface_.RecreateSurfaceResources();
            RenderGhost();
        } else {
            surface_.SuspendSurfaceResources();
        }
    }

    void ShowOrUpdate(const TabDragPreviewInfo& info) {
        if (render_engine_ == nullptr || brush_cache_ == nullptr) {
            return;
        }

        const HMONITOR mon = ::MonitorFromPoint(
            POINT{info.cursor_screen_px.x, info.cursor_screen_px.y},
            MONITOR_DEFAULTTONEAREST);
        const uint32_t dpi = GetDpiForMonitorSafe(mon);
        const int32_t w_px = (std::max)(96, DipToPhysical(kGhostWidthDip, dpi));
        const int32_t h_px = (std::max)(24, DipToPhysical(kGhostHeightDip, dpi));
        const int32_t offset_x = static_cast<int32_t>(
            std::lround(static_cast<float>(w_px) * std::clamp(info.anchor_ratio_x, 0.02f, 0.98f)));
        const int32_t offset_y = static_cast<int32_t>(
            std::lround(static_cast<float>(h_px) * std::clamp(info.anchor_ratio_y, 0.02f, 0.98f)));
        const int32_t pos_x = info.cursor_screen_px.x - offset_x;
        const int32_t pos_y = info.cursor_screen_px.y - offset_y;
        const RectI target_bounds = RectI::FromXYWH(pos_x, pos_y, w_px, h_px);

        bool needs_repaint = !visible_ ||
                             dpi != last_dpi_ ||
                             info.icon_glyph != icon_glyph_ ||
                             info.title != title_;

        if (!IsValid()) {
            os::WindowCreateParams params{};
            params.class_name = kGhostWindowClass;
            params.window_name = L"";
            params.style = WS_POPUP;
            params.ex_style =
                WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
            params.bounds = target_bounds;
            if (!Create(params)) {
                return;
            }
            material_applied_ = false;
            needs_repaint = true;
        }

        if (!material_applied_) {
            ApplyGhostMaterial();
        }

        if (!surface_.IsValid()) {
            if (!surface_.Initialize(render_engine_, GetHwnd(), w_px, h_px, dpi)) {
                return;
            }
            needs_repaint = true;
        } else if (surface_.IsSuspended() ||
                   surface_.GetSizePx() != SizeI{w_px, h_px} ||
                   surface_.GetDpi() != dpi) {
            if (!surface_.Resize(w_px, h_px, dpi)) {
                return;
            }
            needs_repaint = true;
        }

        icon_glyph_ = info.icon_glyph;
        title_ = info.title;
        last_dpi_ = dpi;

        if (needs_repaint) {
            RenderGhost();
        }

        ::SetWindowPos(
            GetHwnd(),
            HWND_TOPMOST,
            target_bounds.left,
            target_bounds.top,
            target_bounds.Width(),
            target_bounds.Height(),
            SWP_NOACTIVATE | SWP_NOOWNERZORDER | (visible_ ? 0u : SWP_SHOWWINDOW));
        visible_ = true;
    }

    void Dismiss() noexcept {
        if (!visible_ && surface_.IsSuspended()) {
            return;
        }
        visible_ = false;
        if (IsValid()) {
            Hide();
        }
        surface_.SuspendSurfaceResources();
    }

protected:
    void OnPaint() override {
        if (visible_) {
            RenderGhost();
        }
    }

private:
    void ApplyGhostMaterial() noexcept {
        if (!IsValid()) {
            return;
        }
        if (theme_manager_ != nullptr) {
            backdrop_active_ = theme_manager_->ApplyWindowMaterial(
                GetHwnd(),
                core::ShellSurfaceKind::Flyout,
                true);
        } else {
            (void)SetCornerPreference(os::WindowCornerMode::Round);
        }
        material_applied_ = true;
    }

    void RenderGhost() {
        if (!IsValid() || brush_cache_ == nullptr) {
            return;
        }
        surface_.Invalidate();
        if (!surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
            return;
        }

        ID2D1DeviceContext* dc = surface_.GetDeviceContext();
        const SizeF sz = surface_.GetSizeDip();
        const ColorRgba txt_pri = brush_cache_->GetBrushColor(ThemeBrushRole::TextPrimary);
        const bool is_dark = (txt_pri.r > 0.5f);

        const ColorRgba fill_col = backdrop_active_
            ? (is_dark ? ColorRgba{0.15f, 0.15f, 0.17f, 0.80f} : ColorRgba{1.0f, 1.0f, 1.0f, 0.86f})
            : brush_cache_->GetBrushColor(ThemeBrushRole::BgSurface).WithAlpha(0.96f);
        if (auto* bg = brush_cache_->GetOrCreateSolidBrush(fill_col)) {
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, sz.width - 0.5f, sz.height - 0.5f), 8.0f, 8.0f),
                bg);
        }

        if (auto* border = brush_cache_->GetBrush(ThemeBrushRole::BorderSubtle)) {
            dc->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, sz.width - 0.5f, sz.height - 0.5f), 8.0f, 8.0f),
                border,
                1.0f);
        }

        ID2D1Brush* icon_brush = nullptr;
        if (icon_glyph_ == FluentIconGlyph::Folder || icon_glyph_ == FluentIconGlyph::FolderOpen) {
            icon_brush = brush_cache_->GetOrCreateSolidBrush(
                is_dark ? ColorRgba::FromHex("#F5BA45") : ColorRgba::FromHex("#D9961A"));
        } else if (icon_glyph_ == FluentIconGlyph::ThisPC ||
                   icon_glyph_ == FluentIconGlyph::HardDrive ||
                   icon_glyph_ == FluentIconGlyph::UsbDrive ||
                   icon_glyph_ == FluentIconGlyph::OpticalDisc ||
                   icon_glyph_ == FluentIconGlyph::NetworkDrive ||
                   icon_glyph_ == FluentIconGlyph::NetworkGlobe ||
                   icon_glyph_ == FluentIconGlyph::RecycleBinEmpty ||
                   icon_glyph_ == FluentIconGlyph::RecycleBinFull ||
                   icon_glyph_ == FluentIconGlyph::UserFolder) {
            icon_brush = brush_cache_->GetBrush(ThemeBrushRole::AccentTextFill);
        } else {
            icon_brush = brush_cache_->GetBrush(ThemeBrushRole::TextPrimary);
        }

        const RectF icon_rc = RectF::FromXYWH(11.0f, 0.0f, 18.0f, sz.height);
        if (icon_brush != nullptr) {
            brush_cache_->DrawIconGlyph(dc, icon_glyph_, icon_rc, icon_brush, 16.0f);
        }

        const RectF close_rc = RectF::FromXYWH(
            sz.width - TabBarController::kTabCloseButtonSizeDip - 7.0f,
            (sz.height - TabBarController::kTabCloseButtonSizeDip) * 0.5f,
            TabBarController::kTabCloseButtonSizeDip,
            TabBarController::kTabCloseButtonSizeDip);
        brush_cache_->DrawIconGlyph(
            dc,
            FluentIconGlyph::ChromeClose,
            close_rc,
            ThemeBrushRole::TextSecondary,
            9.5f);

        const float text_left = icon_rc.right + 7.0f;
        const float text_right = close_rc.left - 4.0f;
        if (text_right > text_left && !title_.empty()) {
            auto layout = brush_cache_->CreateTextLayout(
                title_,
                TextFormatRole::Body,
                text_right - text_left,
                sz.height,
                true);
            if (layout) {
                if (auto* tb = brush_cache_->GetBrush(ThemeBrushRole::TextPrimary)) {
                    dc->DrawTextLayout(
                        D2D1::Point2F(text_left, 0.0f),
                        layout.Get(),
                        tb,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }

        (void)surface_.EndDrawAndPresent(false);
    }

    core::RenderEngine* render_engine_ = nullptr;
    core::BrushAndFontCache* brush_cache_ = nullptr;
    core::ThemeManager* theme_manager_ = nullptr;
    core::SwapChainSurface surface_;

    FluentIconGlyph icon_glyph_ = FluentIconGlyph::Folder;
    std::wstring title_;
    uint32_t last_dpi_ = kDefaultSystemDpi;
    bool visible_ = false;
    bool material_applied_ = false;
    bool backdrop_active_ = false;
};

// ============================================================================
// Path Normalization & Special View Classification Helpers
// ============================================================================

[[nodiscard]] bool IsThisPcVirtualPath(std::wstring_view path) noexcept {
    return EqualsCaseInsensitiveAsciiW(path, shell_view::kVirtualPathThisPc) ||
           EqualsCaseInsensitiveAsciiW(path, shell_view::kClsidThisPc) ||
           EqualsCaseInsensitiveAsciiW(path, L"shell:ThisPCDesktopFolder") ||
           path == L"此电脑" ||
           path == L"本機" ||
           path == L"此電腦" ||
           EqualsCaseInsensitiveAsciiW(path, L"This PC");
}

[[nodiscard]] bool IsRecycleBinVirtualPath(std::wstring_view path) noexcept {
    return EqualsCaseInsensitiveAsciiW(path, shell_view::kVirtualPathRecycleBin) ||
           EqualsCaseInsensitiveAsciiW(path, shell_view::kClsidRecycleBin) ||
           path == L"回收站" ||
           path == L"資源回收筒" ||
           EqualsCaseInsensitiveAsciiW(path, L"Recycle Bin");
}

[[nodiscard]] bool IsSameNormalizedFolderPath(std::wstring_view a, std::wstring_view b) {
    return HashNormalizedPathFnv1a64(DirectoryEnumerator::NormalizeDirectoryPath(a)) ==
           HashNormalizedPathFnv1a64(DirectoryEnumerator::NormalizeDirectoryPath(b));
}

[[nodiscard]] bool HasNonWhitespace(std::wstring_view sv) noexcept {
    for (wchar_t ch : sv) {
        if (std::iswspace(static_cast<wint_t>(ch)) == 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsPathOnDriveLetter(std::wstring_view path, wchar_t drive_letter) noexcept {
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    if (stripped.size() >= 2 && stripped[1] == L':') {
        return ::towupper(stripped[0]) == ::towupper(drive_letter);
    }
    return false;
}

// ============================================================================
// 3.5.7 (3) Explorer.exe Command-Line Syntax Parser
// Supports direct path, "/select,<path>", "/e,<path>", "/n,<path>", "/root,<path>", "shell:..."
// ============================================================================

struct ParsedExplorerCommand {
    std::wstring folder_or_virtual_path;
    std::vector<std::wstring> select_item_paths;
    bool force_new_window = false;
};

[[nodiscard]] std::wstring UnquoteTrim(std::wstring_view sv) {
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t')) {
        sv.remove_suffix(1);
    }
    if (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        sv.remove_prefix(1);
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

[[nodiscard]] ParsedExplorerCommand ParseExplorerCommandSyntax(
    std::wstring_view raw_folder_or_cmd,
    std::span<const std::wstring> explicit_select_items,
    bool explicit_force_new_window) {
    ParsedExplorerCommand out{};
    out.force_new_window = explicit_force_new_window;
    out.select_item_paths.assign(explicit_select_items.begin(), explicit_select_items.end());

    std::wstring text = UnquoteTrim(raw_folder_or_cmd);
    if (text.empty()) {
        return out;
    }

    bool select_switch = false;

    // Parse leading explorer.exe switches (/n, /e, /root,<path>, /select,<path>)
    for (;;) {
        std::wstring lower_prefix = text.substr(0, (std::min)(text.size(), static_cast<size_t>(12)));
        for (wchar_t& ch : lower_prefix) {
            if (ch >= L'A' && ch <= L'Z') {
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
        }

        if (lower_prefix.starts_with(L"/n,") || lower_prefix.starts_with(L"/n ")) {
            out.force_new_window = true;
            text = UnquoteTrim(std::wstring_view(text).substr(3));
        } else if (lower_prefix == L"/n") {
            out.force_new_window = true;
            text.clear();
            break;
        } else if (lower_prefix.starts_with(L"/e,") || lower_prefix.starts_with(L"/e ")) {
            text = UnquoteTrim(std::wstring_view(text).substr(3));
        } else if (lower_prefix == L"/e") {
            text.clear();
            break;
        } else if (lower_prefix.starts_with(L"/root,") || lower_prefix.starts_with(L"/root ")) {
            text = UnquoteTrim(std::wstring_view(text).substr(6));
        } else if (lower_prefix.starts_with(L"/select,")) {
            select_switch = true;
            text = UnquoteTrim(std::wstring_view(text).substr(8));
            break;
        } else if (lower_prefix.starts_with(L"/select ")) {
            select_switch = true;
            text = UnquoteTrim(std::wstring_view(text).substr(8));
            break;
        } else {
            break;
        }
    }

    if (select_switch && !text.empty()) {
        const std::filesystem::path target_p(text);
        const std::filesystem::path parent_p = target_p.parent_path();
        if (!parent_p.empty()) {
            out.folder_or_virtual_path = parent_p.wstring();
            out.select_item_paths.push_back(text);
        } else {
            out.folder_or_virtual_path = text;
        }
        return out;
    }

    out.folder_or_virtual_path = text;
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

[[nodiscard]] bool IsExternalSystemShellPath(std::wstring_view raw_path) noexcept {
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

[[nodiscard]] std::wstring ResolveShellNamespaceFolderIfApplicable(
    std::wstring_view raw_path,
    const shell_view::DesktopNamespaceModel* desktop_model = nullptr,
    bool* out_open_externally = nullptr) {
    if (out_open_externally != nullptr) {
        *out_open_externally = false;
    }

    std::wstring path_str = UnquoteTrim(raw_path);
    if (path_str.empty()) {
        return {};
    }

    if (path_str.find(L'%') != std::wstring::npos) {
        path_str = UnquoteTrim(os::ProcessLauncher::ExpandEnvStrings(path_str));
        if (path_str.empty()) {
            return {};
        }
    }
    if (path_str.size() == 2 && path_str[1] == L':') {
        path_str.push_back(L'\\');
    }

    if (EqualsCaseInsensitiveAsciiW(path_str, shell_view::kVirtualPathDesktop)) {
        return std::wstring(shell_view::kVirtualPathDesktop);
    }
    if (EqualsCaseInsensitiveAsciiW(path_str, shell_view::kVirtualPathThisPc) ||
        EqualsCaseInsensitiveAsciiW(path_str, L"shell:ThisPCDesktopFolder") ||
        EqualsCaseInsensitiveAsciiW(path_str, shell_view::kClsidThisPc) ||
        EqualsCaseInsensitiveAsciiW(path_str, L"shell:::{20D04FE0-3AEA-1069-A2D8-08002B30309D}")) {
        return std::wstring(shell_view::kVirtualPathThisPc);
    }
    if (EqualsCaseInsensitiveAsciiW(path_str, shell_view::kVirtualPathRecycleBin) ||
        EqualsCaseInsensitiveAsciiW(path_str, shell_view::kClsidRecycleBin) ||
        EqualsCaseInsensitiveAsciiW(path_str, L"shell:::{645FF040-5081-101B-9F08-00AA002F954E}")) {
        return std::wstring(shell_view::kVirtualPathRecycleBin);
    }
    if (EqualsCaseInsensitiveAsciiW(path_str, shell_view::kVirtualPathNetwork) ||
        EqualsCaseInsensitiveAsciiW(path_str, shell_view::kClsidNetwork) ||
        EqualsCaseInsensitiveAsciiW(path_str, L"shell:::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}")) {
        return std::wstring(shell_view::kVirtualPathNetwork);
    }
    if (shell_view::IsLinuxWslRootPath(path_str)) {
        return std::wstring(shell_view::kVirtualPathLinux);
    }
    if (shell_view::IsUncHostRootPath(path_str)) {
        return shell_view::CanonicalizeUncHostRootPath(path_str);
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(path_str)) {
        return shell_view::PortableDeviceManager::CanonicalizePath(path_str);
    }

    if (IsExternalSystemShellPath(path_str)) {
        if (out_open_externally != nullptr) {
            *out_open_externally = true;
        }
        return path_str;
    }

    if (StartsWithCaseInsensitiveAsciiW(path_str, L"shell:") || path_str.starts_with(L"::{")) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(::SHParseDisplayName(path_str.c_str(), nullptr, &pidl, 0, nullptr)) &&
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
                return std::wstring(shell_view::kVirtualPathThisPc);
            }
            if (EqualsCaseInsensitiveAsciiW(parsing_name, shell_view::kClsidRecycleBin)) {
                ::CoTaskMemFree(pidl);
                return std::wstring(shell_view::kVirtualPathRecycleBin);
            }
            if (EqualsCaseInsensitiveAsciiW(parsing_name, shell_view::kClsidNetwork)) {
                ::CoTaskMemFree(pidl);
                return std::wstring(shell_view::kVirtualPathNetwork);
            }
            if (shell_view::IsLinuxWslRootPath(parsing_name)) {
                ::CoTaskMemFree(pidl);
                return std::wstring(shell_view::kVirtualPathLinux);
            }
            if (IsExternalSystemShellPath(parsing_name)) {
                ::CoTaskMemFree(pidl);
                if (out_open_externally != nullptr) {
                    *out_open_externally = true;
                }
                return path_str;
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
                if (desktop_model != nullptr &&
                    !desktop_model->GetPersonalDesktopPath().empty() &&
                    IsSameNormalizedFolderPath(fs_path, desktop_model->GetPersonalDesktopPath().wstring())) {
                    return std::wstring(shell_view::kVirtualPathDesktop);
                }
                return fs_path;
            }
        }
    }

    if (desktop_model != nullptr &&
        !desktop_model->GetPersonalDesktopPath().empty() &&
        IsSameNormalizedFolderPath(path_str, desktop_model->GetPersonalDesktopPath().wstring())) {
        return std::wstring(shell_view::kVirtualPathDesktop);
    }

    return path_str;
}

// ============================================================================
// 3.5.7 (1) Background STA CLSID_ShellWindows Read-Only Minimal Location Stub
// Intercepts shell32.dll!SHOpenFolderAndSelectItems (FindWindowSW ->
// IShellBrowser::QueryActiveShellView -> IShellView::SelectItem) and routes
// the target folder + selected items directly to EventBus::PostToMainThread
// while returning get_Count == 0 for external automation safety!
// ============================================================================

// Validates that raw_bytes [0..max_bytes) contains a well-formed, 2-byte zero-terminated
// ITEMIDLIST chain without reading past max_bytes (prevents heap OOB reads on untrusted SAFEARRAYs).
[[nodiscard]] bool ValidateBoundedPidl(const void* raw_data, size_t max_bytes) noexcept {
    if (!raw_data || max_bytes < sizeof(USHORT) || max_bytes > 65536) {
        return false;
    }
    const auto* base = static_cast<const uint8_t*>(raw_data);
    size_t offset = 0;
    while (offset + sizeof(USHORT) <= max_bytes) {
        USHORT cb = 0;
        std::memcpy(&cb, base + offset, sizeof(USHORT));
        if (cb == 0) {
            return true; // Found valid 2-byte terminator within bounds
        }
        if (cb < sizeof(USHORT) || offset + cb > max_bytes) {
            return false;
        }
        offset += cb;
    }
    return false;
}

[[nodiscard]] PIDLIST_ABSOLUTE ExtractPidlFromVariant(const VARIANT* var, int depth = 0) noexcept {
    if (!var || depth > 4) {
        return nullptr;
    }
    if (var->vt == (VT_BYREF | VT_VARIANT) && var->pvarVal) {
        return ExtractPidlFromVariant(var->pvarVal, depth + 1);
    }

    // Standard SHOpenFolderAndSelectItems format: VT_ARRAY | VT_UI1 SAFEARRAY containing PIDL bytes
    if ((var->vt & VT_ARRAY) != 0) {
        SAFEARRAY* psa = ((var->vt & VT_BYREF) != 0)
                             ? (var->pparray ? *var->pparray : nullptr)
                             : var->parray;
        if (psa && ::SafeArrayGetDim(psa) == 1 && ::SafeArrayGetElemsize(psa) == 1) {
            LONG lbound = 0;
            LONG ubound = -1;
            if (SUCCEEDED(::SafeArrayGetLBound(psa, 1, &lbound)) &&
                SUCCEEDED(::SafeArrayGetUBound(psa, 1, &ubound)) &&
                ubound >= lbound) {
                const size_t byte_len = static_cast<size_t>(ubound - lbound) + 1;
                void* raw_data = nullptr;
                if (SUCCEEDED(::SafeArrayAccessData(psa, &raw_data)) && raw_data != nullptr) {
                    PIDLIST_ABSOLUTE cloned = nullptr;
                    if (ValidateBoundedPidl(raw_data, byte_len)) {
                        cloned = ::ILCloneFull(static_cast<PCUIDLIST_ABSOLUTE>(raw_data));
                    }
                    ::SafeArrayUnaccessData(psa);
                    return cloned;
                }
            }
        }
    }

    if (var->vt == VT_BSTR && var->bstrVal != nullptr) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(::SHParseDisplayName(var->bstrVal, nullptr, &pidl, 0, nullptr))) {
            return pidl;
        }
    }

    return nullptr;
}

[[nodiscard]] std::wstring ConvertPidlToParsingPath(PCIDLIST_ABSOLUTE pidl) {
    if (!pidl) {
        return L"";
    }
    PWSTR psz_name = nullptr;
    if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &psz_name)) && psz_name) {
        std::wstring result(psz_name);
        ::CoTaskMemFree(psz_name);
        return result;
    }
    if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &psz_name)) && psz_name) {
        std::wstring result(psz_name);
        ::CoTaskMemFree(psz_name);
        return result;
    }
    return L"";
}

// Shared session state for a single FindWindowSW -> SelectItem interception sequence
struct ShellSelectSession : public std::enable_shared_from_this<ShellSelectSession> {
    core::EventBus* event_bus = nullptr;
    core::ThreadPool* thread_pool = nullptr;
    PIDLIST_ABSOLUTE folder_pidl = nullptr;
    std::wstring folder_path;
    std::mutex mutex;
    std::vector<std::wstring> selected_paths;
    uint64_t select_seq = 0;
    bool had_explicit_pidl = false;
    bool has_recorded_selection = false;
    bool allow_dispatch = false;
    bool dispatched = false;

    explicit ShellSelectSession(
        core::EventBus* bus,
        core::ThreadPool* pool,
        PIDLIST_ABSOLUTE pidl,
        std::wstring path,
        bool explicit_pidl = false)
        : event_bus(bus),
          thread_pool(pool),
          folder_pidl(pidl),
          folder_path(std::move(path)),
          had_explicit_pidl(explicit_pidl) {}

    ~ShellSelectSession() {
        try {
            FlushDispatchIfNeeded();
        } catch (...) {
        }
        if (folder_pidl) {
            ::CoTaskMemFree(folder_pidl);
            folder_pidl = nullptr;
        }
    }

    void MarkWebBrowserAppQueried() noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        if (had_explicit_pidl && !folder_path.empty()) {
            allow_dispatch = true;
        }
    }

    [[nodiscard]] bool HasRecordedSelection() noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        return has_recorded_selection;
    }

    void EnableDispatchAndFlush() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            allow_dispatch = true;
        }
        FlushDispatchIfNeeded();
    }

    void RecordSelectedChild(PCUITEMID_CHILD child_pidl, UINT flags) {
        uint64_t cur_seq = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (dispatched) {
                return;
            }
            has_recorded_selection = true;
            allow_dispatch = true;
            if ((flags & SVSI_DESELECTOTHERS) != 0) {
                selected_paths.clear();
            }
            if ((flags & SVSI_SELECT) != 0 && child_pidl && folder_pidl) {
                PIDLIST_ABSOLUTE full_item_pidl = ::ILCombine(folder_pidl, child_pidl);
                if (full_item_pidl) {
                    std::wstring item_path = ConvertPidlToParsingPath(full_item_pidl);
                    ::CoTaskMemFree(full_item_pidl);
                    if (!item_path.empty()) {
                        selected_paths.push_back(std::move(item_path));
                    }
                }
            }
            cur_seq = ++select_seq;
        }

        // Schedule a short 40ms coalesced auto-flush in case the caller is a GC'd runtime
        // (.NET / PowerShell / Electron) that delays releasing COM RCWs.
        if (thread_pool) {
            std::weak_ptr<ShellSelectSession> weak_self = weak_from_this();
            thread_pool->SubmitMta([weak_self, cur_seq]() noexcept {
                ::Sleep(40);
                if (auto self = weak_self.lock()) {
                    try {
                        bool should_flush = false;
                        {
                            std::lock_guard<std::mutex> lock(self->mutex);
                            should_flush = (!self->dispatched && self->select_seq == cur_seq);
                        }
                        if (should_flush) {
                            self->FlushDispatchIfNeeded();
                        }
                    } catch (...) {
                    }
                }
            });
        }
    }

    void RecordBrowseObject(PCUIDLIST_RELATIVE pidl, UINT flags) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (dispatched) {
                return;
            }
            if (pidl != nullptr) {
                std::wstring resolved;
                if ((flags & SBSP_RELATIVE) != 0 && folder_pidl != nullptr) {
                    if (PIDLIST_ABSOLUTE combined = ::ILCombine(folder_pidl, pidl)) {
                        resolved = ConvertPidlToParsingPath(combined);
                        ::CoTaskMemFree(combined);
                    }
                } else if ((flags & SBSP_PARENT) != 0 && folder_pidl != nullptr) {
                    if (PIDLIST_ABSOLUTE cloned = ::ILCloneFull(folder_pidl)) {
                        ::ILRemoveLastID(cloned);
                        resolved = ConvertPidlToParsingPath(cloned);
                        ::CoTaskMemFree(cloned);
                    }
                } else {
                    resolved = ConvertPidlToParsingPath(reinterpret_cast<PCIDLIST_ABSOLUTE>(pidl));
                }
                if (!resolved.empty()) {
                    folder_path = std::move(resolved);
                    selected_paths.clear();
                }
            }
            if (folder_path.empty()) {
                return;
            }
            allow_dispatch = true;
        }
        FlushDispatchIfNeeded();
    }

    void FlushDispatchIfNeeded() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!allow_dispatch || dispatched || !event_bus || folder_path.empty()) {
            return;
        }
        dispatched = true;

        events::RequestNavigateAndSelectEvent ev{};
        ev.folderOrVirtualPath = folder_path;
        ev.selectItemPaths = selected_paths;
        ev.forceNewWindow = false;
        ev.openInNewTab = true;
        event_bus->PostToMainThread(std::move(ev));
    }
};

// Minimal IShellView location stub that captures SelectItem calls from SHOpenFolderAndSelectItems.
// Every COM entry point enforces null-pointer validation & try/catch isolation!
class MinimalShellViewStub final : public IShellView {
public:
    explicit MinimalShellViewStub(std::shared_ptr<ShellSelectSession> session) noexcept
        : session_(std::move(session)) {}

    ~MinimalShellViewStub() {
        try {
            if (session_ && session_->HasRecordedSelection()) {
                session_->FlushDispatchIfNeeded();
            }
        } catch (...) {
        }
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IOleWindow || riid == IID_IShellView) {
            *ppv = static_cast<IShellView*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    // IOleWindow
    STDMETHODIMP GetWindow(HWND* phwnd) noexcept override {
        if (!phwnd) return E_POINTER;
        *phwnd = nullptr;
        return S_OK;
    }
    STDMETHODIMP ContextSensitiveHelp(BOOL) noexcept override { return E_NOTIMPL; }

    // IShellView
    STDMETHODIMP TranslateAccelerator(MSG*) noexcept override { return S_FALSE; }
    STDMETHODIMP EnableModeless(BOOL) noexcept override { return S_OK; }
    STDMETHODIMP UIActivate(UINT) noexcept override { return S_OK; }
    STDMETHODIMP Refresh() noexcept override { return S_OK; }
    STDMETHODIMP CreateViewWindow(IShellView*, LPCFOLDERSETTINGS, IShellBrowser*, RECT*, HWND* phwnd) noexcept override {
        if (phwnd) *phwnd = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP DestroyViewWindow() noexcept override { return S_OK; }
    STDMETHODIMP GetCurrentInfo(LPFOLDERSETTINGS pfs) noexcept override {
        if (!pfs) return E_POINTER;
        return E_NOTIMPL;
    }
    STDMETHODIMP AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE, LPARAM) noexcept override {
        return E_NOTIMPL;
    }
    STDMETHODIMP SaveViewState() noexcept override { return S_OK; }

    STDMETHODIMP SelectItem(LPCITEMIDLIST pidlItem, UINT uFlags) noexcept override {
        try {
            if (session_) {
                session_->RecordSelectedChild(pidlItem, uFlags);
            }
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

    STDMETHODIMP GetItemObject(UINT, REFIID, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

private:
    volatile ULONG ref_count_ = 1;
    std::shared_ptr<ShellSelectSession> session_;
};

// Minimal IWebBrowserApp + IServiceProvider + IShellBrowser location stub returned by FindWindowSW.
// Win11 shell32.dll!SHOpenOrGetFolderView queries IWebBrowserApp -> get_Document ->
// IUnknown_QueryService(SID_SFolderView, IID_IShellView) -> IShellView::SelectItem.
class MinimalShellBrowserStub final
    : public IWebBrowserApp,
      public IServiceProvider,
      public IShellBrowser {
public:
    explicit MinimalShellBrowserStub(std::shared_ptr<ShellSelectSession> session) noexcept
        : session_(std::move(session)) {}

    ~MinimalShellBrowserStub() = default;

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown ||
            riid == IID_IDispatch ||
            riid == __uuidof(IWebBrowser) ||
            riid == __uuidof(IWebBrowserApp)) {
            if (riid == __uuidof(IWebBrowserApp) && session_) {
                session_->MarkWebBrowserAppQueried();
            }
            *ppv = static_cast<IWebBrowserApp*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IServiceProvider) {
            *ppv = static_cast<IServiceProvider*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IOleWindow || riid == IID_IShellBrowser) {
            *ppv = static_cast<IShellBrowser*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    // IDispatch (strictly returns E_NOTIMPL for legacy automation requests)
    STDMETHODIMP GetTypeInfoCount(UINT* pctinfo) noexcept override {
        if (!pctinfo) return E_POINTER;
        *pctinfo = 0;
        return S_OK;
    }
    STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo** ppTInfo) noexcept override {
        if (!ppTInfo) return E_POINTER;
        *ppTInfo = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) noexcept override {
        return E_NOTIMPL;
    }
    STDMETHODIMP Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) noexcept override {
        return E_NOTIMPL;
    }

    // IWebBrowser (only get_Document is required by SHOpenOrGetFolderView; all others fail cleanly)
    STDMETHODIMP GoBack() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GoForward() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GoHome() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GoSearch() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Navigate(BSTR, VARIANT*, VARIANT*, VARIANT*, VARIANT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Refresh() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Refresh2(VARIANT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Stop() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_Application(IDispatch** ppDisp) noexcept override {
        if (!ppDisp) return E_POINTER;
        *ppDisp = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Parent(IDispatch** ppDisp) noexcept override {
        if (!ppDisp) return E_POINTER;
        *ppDisp = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Container(IDispatch** ppDisp) noexcept override {
        if (!ppDisp) return E_POINTER;
        *ppDisp = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Document(IDispatch** ppDisp) noexcept override {
        if (!ppDisp) return E_POINTER;
        *ppDisp = static_cast<IDispatch*>(static_cast<IWebBrowserApp*>(this));
        AddRef();
        return S_OK;
    }
    STDMETHODIMP get_TopLevelContainer(VARIANT_BOOL* pBool) noexcept override {
        if (!pBool) return E_POINTER;
        *pBool = VARIANT_FALSE;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Type(BSTR* Type) noexcept override {
        if (!Type) return E_POINTER;
        *Type = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Left(long* pl) noexcept override {
        if (!pl) return E_POINTER;
        *pl = 0;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_Left(long) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_Top(long* pl) noexcept override {
        if (!pl) return E_POINTER;
        *pl = 0;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_Top(long) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_Width(long* pl) noexcept override {
        if (!pl) return E_POINTER;
        *pl = 0;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_Width(long) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_Height(long* pl) noexcept override {
        if (!pl) return E_POINTER;
        *pl = 0;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_Height(long) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_LocationName(BSTR* LocationName) noexcept override {
        if (!LocationName) return E_POINTER;
        *LocationName = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_LocationURL(BSTR* LocationURL) noexcept override {
        if (!LocationURL) return E_POINTER;
        *LocationURL = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Busy(VARIANT_BOOL* pBool) noexcept override {
        if (!pBool) return E_POINTER;
        *pBool = VARIANT_FALSE;
        return E_NOTIMPL;
    }

    // IWebBrowserApp
    STDMETHODIMP Quit() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP ClientToWindow(int*, int*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP PutProperty(BSTR, VARIANT) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetProperty(BSTR, VARIANT* pvtValue) noexcept override {
        if (!pvtValue) return E_POINTER;
        ::VariantInit(pvtValue);
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Name(BSTR* Name) noexcept override {
        if (!Name) return E_POINTER;
        *Name = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_HWND(SHANDLE_PTR* pHWND) noexcept override {
        if (!pHWND) return E_POINTER;
        *pHWND = 0;
        // Returning E_FAIL skips ShowWindow/SetForegroundWindow on our hidden message-only stub
        // HWND; the real FileExplorerWindow activates itself when dispatched on the main thread.
        return E_FAIL;
    }
    STDMETHODIMP get_FullName(BSTR* FullName) noexcept override {
        if (!FullName) return E_POINTER;
        *FullName = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Path(BSTR* Path) noexcept override {
        if (!Path) return E_POINTER;
        *Path = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP get_Visible(VARIANT_BOOL* pBool) noexcept override {
        if (!pBool) return E_POINTER;
        *pBool = VARIANT_FALSE;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_Visible(VARIANT_BOOL) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_StatusBar(VARIANT_BOOL* pBool) noexcept override {
        if (!pBool) return E_POINTER;
        *pBool = VARIANT_FALSE;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_StatusBar(VARIANT_BOOL) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_StatusText(BSTR* StatusText) noexcept override {
        if (!StatusText) return E_POINTER;
        *StatusText = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_StatusText(BSTR) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_ToolBar(int* Value) noexcept override {
        if (!Value) return E_POINTER;
        *Value = 0;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_ToolBar(int) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_MenuBar(VARIANT_BOOL* Value) noexcept override {
        if (!Value) return E_POINTER;
        *Value = VARIANT_FALSE;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_MenuBar(VARIANT_BOOL) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_FullScreen(VARIANT_BOOL* pbFullScreen) noexcept override {
        if (!pbFullScreen) return E_POINTER;
        *pbFullScreen = VARIANT_FALSE;
        return E_NOTIMPL;
    }
    STDMETHODIMP put_FullScreen(VARIANT_BOOL) noexcept override { return E_NOTIMPL; }

    // IServiceProvider
    STDMETHODIMP QueryService(REFGUID guidService, REFIID riid, void** ppvObject) noexcept override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        try {
            if (guidService == SID_STopLevelBrowser ||
                guidService == SID_SShellBrowser ||
                guidService == IID_IShellBrowser) {
                return QueryInterface(riid, ppvObject);
            }
            if (guidService == __uuidof(IFolderView) || guidService == IID_IShellView) {
                auto* view = new (std::nothrow) MinimalShellViewStub(session_);
                if (!view) {
                    return E_OUTOFMEMORY;
                }
                const HRESULT hr = view->QueryInterface(riid, ppvObject);
                view->Release();
                return hr;
            }
            return E_NOINTERFACE;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

    // IOleWindow
    STDMETHODIMP GetWindow(HWND* phwnd) noexcept override {
        if (!phwnd) return E_POINTER;
        *phwnd = nullptr;
        return S_OK;
    }
    STDMETHODIMP ContextSensitiveHelp(BOOL) noexcept override { return E_NOTIMPL; }

    // IShellBrowser
    STDMETHODIMP InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetMenuSB(HMENU, HOLEMENU, HWND) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP RemoveMenusSB(HMENU) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetStatusTextSB(LPCWSTR) noexcept override { return S_OK; }
    STDMETHODIMP EnableModelessSB(BOOL) noexcept override { return S_OK; }
    STDMETHODIMP TranslateAcceleratorSB(MSG*, WORD) noexcept override { return S_FALSE; }
    STDMETHODIMP BrowseObject(PCUIDLIST_RELATIVE pidl, UINT wFlags) noexcept override {
        try {
            if (session_) {
                session_->RecordBrowseObject(pidl, wFlags);
            }
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }
    STDMETHODIMP GetViewStateStream(DWORD, IStream** ppStrm) noexcept override {
        if (!ppStrm) return E_POINTER;
        *ppStrm = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetControlWindow(UINT, HWND* phwnd) noexcept override {
        if (!phwnd) return E_POINTER;
        *phwnd = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT* pret) noexcept override {
        if (pret) *pret = 0;
        return E_NOTIMPL;
    }

    STDMETHODIMP QueryActiveShellView(IShellView** ppshv) noexcept override {
        if (!ppshv) return E_POINTER;
        *ppshv = nullptr;
        try {
            auto* view = new (std::nothrow) MinimalShellViewStub(session_);
            if (!view) {
                return E_OUTOFMEMORY;
            }
            *ppshv = view;
            return S_OK;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

    STDMETHODIMP OnViewWindowActive(IShellView*) noexcept override { return S_OK; }
    STDMETHODIMP SetToolbarItems(LPTBBUTTONSB, UINT, UINT) noexcept override { return E_NOTIMPL; }

private:
    volatile ULONG ref_count_ = 1;
    std::shared_ptr<ShellSelectSession> session_;
};

// Empty COM IEnumVARIANT returned by MinimalShellWindowsService::_NewEnum so
// out-of-process callers (e.g. PowerToys Peek, .NET SHDocVw) cleanly observe
// zero Explorer windows instead of treating S_FALSE/nullptr as a COM failure.
class EmptyShellWindowsEnumVariant final : public IEnumVARIANT {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IEnumVARIANT) {
            *ppv = static_cast<IEnumVARIANT*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    STDMETHODIMP Next(ULONG celt, VARIANT* rgVar, ULONG* pCeltFetched) noexcept override {
        if (celt > 0 && rgVar == nullptr) return E_POINTER;
        if (celt > 1 && pCeltFetched == nullptr) return E_INVALIDARG;
        if (pCeltFetched != nullptr) {
            *pCeltFetched = 0;
        }
        return (celt == 0) ? S_OK : S_FALSE;
    }

    STDMETHODIMP Skip(ULONG celt) noexcept override {
        return (celt == 0) ? S_OK : S_FALSE;
    }

    STDMETHODIMP Reset() noexcept override {
        return S_OK;
    }

    STDMETHODIMP Clone(IEnumVARIANT** ppEnum) noexcept override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = nullptr;
        auto* clone = new (std::nothrow) EmptyShellWindowsEnumVariant();
        if (!clone) return E_OUTOFMEMORY;
        *ppEnum = clone;
        return S_OK;
    }

private:
    volatile ULONG ref_count_ = 1;
};

// Minimal IShellWindows implementation registered on the dedicated STA thread
class MinimalShellWindowsService final : public IShellWindows {
public:
    MinimalShellWindowsService(
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        HWND dummy_hwnd) noexcept
        : event_bus_(event_bus),
          thread_pool_(thread_pool),
          dummy_hwnd_(dummy_hwnd) {}

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IDispatch || riid == IID_IShellWindows) {
            *ppv = static_cast<IShellWindows*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    // IDispatch
    STDMETHODIMP GetTypeInfoCount(UINT* pctinfo) noexcept override {
        if (!pctinfo) return E_POINTER;
        *pctinfo = 0;
        return S_OK;
    }
    STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo** ppTInfo) noexcept override {
        if (!ppTInfo) return E_POINTER;
        *ppTInfo = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) noexcept override {
        return E_NOTIMPL;
    }
    STDMETHODIMP Invoke(
        DISPID dispIdMember,
        REFIID riid,
        LCID,
        WORD wFlags,
        DISPPARAMS*,
        VARIANT* pVarResult,
        EXCEPINFO*,
        UINT*) noexcept override {
        if (riid != IID_NULL) return DISP_E_UNKNOWNINTERFACE;
        if (dispIdMember == DISPID_NEWENUM &&
            (wFlags & (DISPATCH_METHOD | DISPATCH_PROPERTYGET)) != 0) {
            if (!pVarResult) return S_OK;
            ::VariantInit(pVarResult);
            IUnknown* enumerator = nullptr;
            const HRESULT hr = _NewEnum(&enumerator);
            if (FAILED(hr)) return hr;
            pVarResult->vt = VT_UNKNOWN;
            pVarResult->punkVal = enumerator;
            return S_OK;
        }
        return E_NOTIMPL;
    }

    // IShellWindows (get_Count always returns 0; FindWindowSW intercepts SHOpenFolderAndSelectItems)
    STDMETHODIMP get_Count(long* Count) noexcept override {
        if (!Count) return E_POINTER;
        *Count = 0;
        return S_OK;
    }

    STDMETHODIMP Item(VARIANT, IDispatch** Folder) noexcept override {
        if (!Folder) return E_POINTER;
        *Folder = nullptr;
        return S_FALSE;
    }

    STDMETHODIMP _NewEnum(IUnknown** ppunk) noexcept override {
        if (!ppunk) return E_POINTER;
        *ppunk = nullptr;
        auto* enumerator = new (std::nothrow) EmptyShellWindowsEnumVariant();
        if (!enumerator) return E_OUTOFMEMORY;
        *ppunk = static_cast<IUnknown*>(enumerator);
        return S_OK;
    }

    STDMETHODIMP Register(IDispatch*, long, int, long* plCookie) noexcept override {
        if (plCookie) *plCookie = 1;
        return S_OK;
    }

    STDMETHODIMP RegisterPending(long, VARIANT*, VARIANT*, int, long* plCookie) noexcept override {
        if (plCookie) *plCookie = 1;
        return S_OK;
    }

    STDMETHODIMP Revoke(long) noexcept override { return S_OK; }
    STDMETHODIMP OnNavigate(long, VARIANT*) noexcept override { return S_OK; }
    STDMETHODIMP OnActivated(long, VARIANT_BOOL) noexcept override { return S_OK; }

    STDMETHODIMP FindWindowSW(
        VARIANT* pvarLoc,
        VARIANT* pvarLocRoot,
        int swClass,
        long* pHwnd,
        int swfwOptions,
        IDispatch** ppdispOut) noexcept override {
        (void)pvarLocRoot;

        if (pHwnd) {
            *pHwnd = static_cast<long>(reinterpret_cast<intptr_t>(dummy_hwnd_));
        }
        if (ppdispOut) {
            *ppdispOut = nullptr;
        }
        if ((swfwOptions & SWFO_NEEDDISPATCH) != 0 && ppdispOut == nullptr) {
            return E_POINTER;
        }

        PIDLIST_ABSOLUTE folder_pidl = nullptr;
        try {
            folder_pidl = ExtractPidlFromVariant(pvarLoc);
            std::wstring folder_path = ConvertPidlToParsingPath(folder_pidl);
            const bool had_explicit_pidl = !folder_path.empty();

            // Support SWC_DESKTOP (8) when SHOpenFolderAndSelectItems targets an item on Desktop!
            if (folder_path.empty() && swClass == SWC_DESKTOP) {
                if (folder_pidl) {
                    ::CoTaskMemFree(folder_pidl);
                    folder_pidl = nullptr;
                }
                if (SUCCEEDED(::SHGetKnownFolderIDList(FOLDERID_Desktop, 0, nullptr, &folder_pidl)) &&
                    folder_pidl != nullptr) {
                    folder_path = std::wstring(shell_view::kVirtualPathDesktop);
                }
            }

            if (folder_path.empty()) {
                if (folder_pidl) {
                    ::CoTaskMemFree(folder_pidl);
                }
                if (pHwnd) {
                    *pHwnd = 0;
                }
                return S_FALSE;
            }

            auto eq_icase = [](std::wstring_view a, std::wstring_view b) noexcept {
                if (a.size() != b.size()) {
                    return false;
                }
                for (size_t i = 0; i < a.size(); ++i) {
                    if (::towlower(a[i]) != ::towlower(b[i])) {
                        return false;
                    }
                }
                return true;
            };
            const bool is_supported_virtual_clsid =
                eq_icase(folder_path, shell_view::kClsidThisPc) ||
                eq_icase(folder_path, shell_view::kClsidRecycleBin) ||
                eq_icase(folder_path, shell_view::kClsidUserFiles) ||
                eq_icase(folder_path, shell_view::kClsidNetwork);
            if (shell_view::IsControlPanelVirtualPath(folder_path) ||
                (folder_path.starts_with(L"::{") && !is_supported_virtual_clsid)) {
                if (folder_pidl) {
                    ::CoTaskMemFree(folder_pidl);
                }
                if (pHwnd) {
                    *pHwnd = 0;
                }
                return S_FALSE;
            }

            auto session = std::make_shared<ShellSelectSession>(
                event_bus_,
                thread_pool_,
                folder_pidl,
                std::move(folder_path),
                had_explicit_pidl);
            folder_pidl = nullptr; // Ownership transferred to session

            if ((swfwOptions & SWFO_NEEDDISPATCH) != 0 && ppdispOut != nullptr) {
                auto* browser = new (std::nothrow) MinimalShellBrowserStub(std::move(session));
                if (!browser) {
                    return E_OUTOFMEMORY;
                }
                *ppdispOut = static_cast<IDispatch*>(static_cast<IWebBrowserApp*>(browser));
                return S_OK;
            }

            session->EnableDispatchAndFlush();
            return S_OK;
        } catch (const std::bad_alloc&) {
            if (folder_pidl) {
                ::CoTaskMemFree(folder_pidl);
            }
            return E_OUTOFMEMORY;
        } catch (...) {
            if (folder_pidl) {
                ::CoTaskMemFree(folder_pidl);
            }
            return E_FAIL;
        }
    }

    STDMETHODIMP OnCreated(long, IUnknown*) noexcept override { return S_OK; }
    STDMETHODIMP ProcessAttachDetach(VARIANT_BOOL) noexcept override { return S_OK; }

private:
    volatile ULONG ref_count_ = 1;
    core::EventBus* event_bus_ = nullptr;
    core::ThreadPool* thread_pool_ = nullptr;
    HWND dummy_hwnd_ = nullptr;
};

class ShellWindowsClassFactory final : public IClassFactory {
public:
    ShellWindowsClassFactory(
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool,
        HWND dummy_hwnd) noexcept
        : event_bus_(event_bus),
          thread_pool_(thread_pool),
          dummy_hwnd_(dummy_hwnd) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    STDMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppvObject) noexcept override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (pUnkOuter != nullptr) {
            return CLASS_E_NOAGGREGATION;
        }
        try {
            auto* service = new (std::nothrow)
                MinimalShellWindowsService(event_bus_, thread_pool_, dummy_hwnd_);
            if (!service) {
                return E_OUTOFMEMORY;
            }
            const HRESULT hr = service->QueryInterface(riid, ppvObject);
            service->Release();
            return hr;
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
    }

    STDMETHODIMP LockServer(BOOL) noexcept override { return S_OK; }

private:
    volatile ULONG ref_count_ = 1;
    core::EventBus* event_bus_ = nullptr;
    core::ThreadPool* thread_pool_ = nullptr;
    HWND dummy_hwnd_ = nullptr;
};

// ============================================================================
// 3.5.7 (2) Precision Registry Shell Verb Delegation (Strictly Directory & Drive)
// Never modifies "Folder" so Control Panel & system virtual links stay intact!
// Writes LiteShellManaged=1 and DelegateExecute="" so HKCR merged view shadows
// HKLM's Explorer DelegateExecute without clobbering user custom handlers.
// ============================================================================

constexpr wchar_t kVerbManagedMarkerName[] = L"LiteShellManaged";
constexpr wchar_t kWinlogonSubKey[] =
    L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";

[[nodiscard]] std::wstring GetCurrentExecutableFullPath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(
            nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            return {};
        }
        buf.resize(buf.size() * 2, L'\0');
    }
}

[[nodiscard]] bool IsLiteShellInstalledAsWinlogonShell() noexcept {
    HKEY hwinlogon = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            kWinlogonSubKey,
            0,
            KEY_QUERY_VALUE,
            &hwinlogon) != ERROR_SUCCESS) {
        return false;
    }

    wchar_t shell_buf[MAX_PATH * 2]{};
    DWORD bytes = sizeof(shell_buf);
    DWORD type = 0;
    const LSTATUS st = ::RegQueryValueExW(
        hwinlogon,
        L"Shell",
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(shell_buf),
        &bytes);
    ::RegCloseKey(hwinlogon);

    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return false;
    }
    shell_buf[std::size(shell_buf) - 1] = L'\0';
    std::wstring lower_val(shell_buf);
    for (wchar_t& ch : lower_val) {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    return lower_val.find(L"liteshell") != std::wstring::npos;
}

void WriteManagedShellDefaultVerbInHkcu(const wchar_t* shell_sub_key) noexcept {
    if (shell_sub_key == nullptr || shell_sub_key[0] == L'\0') {
        return;
    }

    HKEY hshell = nullptr;
    DWORD disposition = 0;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            shell_sub_key,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr,
            &hshell,
            &disposition) != ERROR_SUCCESS) {
        return;
    }

    DWORD shell_marker = 0;
    DWORD shell_marker_cb = sizeof(shell_marker);
    DWORD shell_marker_type = 0;
    const bool is_shell_managed =
        (::RegQueryValueExW(
             hshell,
             kVerbManagedMarkerName,
             nullptr,
             &shell_marker_type,
             reinterpret_cast<LPBYTE>(&shell_marker),
             &shell_marker_cb) == ERROR_SUCCESS &&
         shell_marker_type == REG_DWORD &&
         shell_marker == 1u);

    wchar_t existing_def[MAX_PATH]{};
    DWORD def_cb = sizeof(existing_def) - sizeof(wchar_t);
    DWORD def_type = 0;
    const LSTATUS def_st = ::RegQueryValueExW(
        hshell,
        nullptr,
        nullptr,
        &def_type,
        reinterpret_cast<LPBYTE>(existing_def),
        &def_cb);

    bool can_set_default = is_shell_managed;
    if (!can_set_default) {
        if (def_st == ERROR_FILE_NOT_FOUND || (def_st == ERROR_SUCCESS && def_cb == 0)) {
            can_set_default = true;
        } else if (def_st == ERROR_SUCCESS && (def_type == REG_SZ || def_type == REG_EXPAND_SZ)) {
            existing_def[std::size(existing_def) - 1] = L'\0';
            if (existing_def[0] == L'\0' ||
                ::_wcsicmp(existing_def, L"none") == 0 ||
                ::_wcsicmp(existing_def, L"open") == 0) {
                can_set_default = true;
            }
        }
    }

    if (can_set_default) {
        constexpr wchar_t kOpenVerb[] = L"open";
        ::RegSetValueExW(
            hshell,
            nullptr,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(kOpenVerb),
            sizeof(kOpenVerb));

        const DWORD marker = 1u;
        ::RegSetValueExW(
            hshell,
            kVerbManagedMarkerName,
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&marker),
            sizeof(marker));
    }

    ::RegCloseKey(hshell);
}

void RegisterDirectoryAndDriveShellVerbs() noexcept {
    try {
        const std::wstring exe_path = GetCurrentExecutableFullPath();
        if (exe_path.empty()) {
            return;
        }
        const std::wstring cmd_str = L"\"" + exe_path + L"\" \"%1\"";

        struct VerbKeyPair {
            const wchar_t* cmd_sub_key;
            const wchar_t* shell_sub_key;
        };
        static constexpr VerbKeyPair kSafeKeys[] = {
            {L"Software\\Classes\\Directory\\shell\\open\\command",
             L"Software\\Classes\\Directory\\shell"},
            {L"Software\\Classes\\Drive\\shell\\open\\command",
             L"Software\\Classes\\Drive\\shell"},
            {L"Software\\Classes\\CompressedFolder\\shell\\open\\command",
             L"Software\\Classes\\CompressedFolder\\shell"},
        };

        for (const VerbKeyPair& pair : kSafeKeys) {
            HKEY hkey = nullptr;
            DWORD disposition = 0;
            if (::RegCreateKeyExW(
                    HKEY_CURRENT_USER,
                    pair.cmd_sub_key,
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_SET_VALUE | KEY_QUERY_VALUE,
                    nullptr,
                    &hkey,
                    &disposition) != ERROR_SUCCESS) {
                continue;
            }

            // Respect any pre-existing third-party custom folder handler not managed by LiteShell
            if (disposition == REG_OPENED_EXISTING_KEY) {
                DWORD existing_marker = 0;
                DWORD marker_cb = sizeof(existing_marker);
                const LSTATUS marker_st = ::RegQueryValueExW(
                    hkey,
                    kVerbManagedMarkerName,
                    nullptr,
                    nullptr,
                    reinterpret_cast<LPBYTE>(&existing_marker),
                    &marker_cb);
                if (marker_st != ERROR_SUCCESS || existing_marker != 1) {
                    wchar_t existing_cmd[MAX_PATH * 2]{};
                    DWORD cmd_cb = sizeof(existing_cmd);
                    DWORD cmd_type = 0;
                    if (::RegQueryValueExW(
                            hkey,
                            nullptr,
                            nullptr,
                            &cmd_type,
                            reinterpret_cast<LPBYTE>(existing_cmd),
                            &cmd_cb) == ERROR_SUCCESS &&
                        existing_cmd[0] != L'\0') {
                        existing_cmd[std::size(existing_cmd) - 1] = L'\0';
                        std::wstring lower_cmd(existing_cmd);
                        for (wchar_t& ch : lower_cmd) {
                            ch = static_cast<wchar_t>(::towlower(ch));
                        }
                        if (lower_cmd.find(L"liteshell") == std::wstring::npos) {
                            ::RegCloseKey(hkey);
                            continue;
                        }
                    }
                    wchar_t existing_delegate[128]{};
                    DWORD del_cb = sizeof(existing_delegate);
                    DWORD del_type = 0;
                    if (::RegQueryValueExW(
                            hkey,
                            L"DelegateExecute",
                            nullptr,
                            &del_type,
                            reinterpret_cast<LPBYTE>(existing_delegate),
                            &del_cb) == ERROR_SUCCESS &&
                        (del_type == REG_SZ || del_type == REG_EXPAND_SZ) &&
                        existing_delegate[0] != L'\0') {
                        ::RegCloseKey(hkey);
                        continue;
                    }
                }
            }

            const LSTATUS cmd_st = ::RegSetValueExW(
                hkey,
                nullptr,
                0,
                REG_SZ,
                reinterpret_cast<const BYTE*>(cmd_str.c_str()),
                static_cast<DWORD>((cmd_str.size() + 1) * sizeof(wchar_t)));

            const DWORD marker = 1;
            ::RegSetValueExW(
                hkey,
                kVerbManagedMarkerName,
                0,
                REG_DWORD,
                reinterpret_cast<const BYTE*>(&marker),
                sizeof(marker));

            constexpr wchar_t kEmptyDelegate[] = L"";
            ::RegSetValueExW(
                hkey,
                L"DelegateExecute",
                0,
                REG_SZ,
                reinterpret_cast<const BYTE*>(kEmptyDelegate),
                sizeof(kEmptyDelegate));

            ::RegCloseKey(hkey);

            if (cmd_st == ERROR_SUCCESS) {
                WriteManagedShellDefaultVerbInHkcu(pair.shell_sub_key);
            }
        }

        // Also register HKCU App Paths\explorer.exe -> LiteShell.Host.exe so apps invoking
        // ShellExecuteW("explorer.exe", "/select,...") route directly into LiteShell without flashing.
        constexpr wchar_t kExplorerAppPathSubKey[] =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\explorer.exe";
        HKEY happ = nullptr;
        DWORD app_disp = 0;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                kExplorerAppPathSubKey,
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_SET_VALUE | KEY_QUERY_VALUE,
                nullptr,
                &happ,
                &app_disp) == ERROR_SUCCESS) {
            bool can_write = true;
            if (app_disp == REG_OPENED_EXISTING_KEY) {
                DWORD existing_marker = 0;
                DWORD marker_cb = sizeof(existing_marker);
                if (::RegQueryValueExW(
                        happ,
                        kVerbManagedMarkerName,
                        nullptr,
                        nullptr,
                        reinterpret_cast<LPBYTE>(&existing_marker),
                        &marker_cb) != ERROR_SUCCESS ||
                    existing_marker != 1u) {
                    wchar_t existing_exe[MAX_PATH * 2]{};
                    DWORD exe_cb = sizeof(existing_exe);
                    DWORD exe_type = 0;
                    if (::RegQueryValueExW(
                            happ,
                            nullptr,
                            nullptr,
                            &exe_type,
                            reinterpret_cast<LPBYTE>(existing_exe),
                            &exe_cb) == ERROR_SUCCESS &&
                        existing_exe[0] != L'\0') {
                        existing_exe[std::size(existing_exe) - 1] = L'\0';
                        std::wstring lower_exe(existing_exe);
                        for (wchar_t& ch : lower_exe) {
                            ch = static_cast<wchar_t>(::towlower(ch));
                        }
                        if (lower_exe.find(L"liteshell") == std::wstring::npos) {
                            can_write = false;
                        }
                    }
                }
            }
            if (can_write) {
                (void)::RegSetValueExW(
                    happ,
                    nullptr,
                    0,
                    REG_SZ,
                    reinterpret_cast<const BYTE*>(exe_path.c_str()),
                    static_cast<DWORD>((exe_path.size() + 1) * sizeof(wchar_t)));
                const std::wstring dir_path = std::filesystem::path(exe_path).parent_path().wstring();
                if (!dir_path.empty()) {
                    (void)::RegSetValueExW(
                        happ,
                        L"Path",
                        0,
                        REG_SZ,
                        reinterpret_cast<const BYTE*>(dir_path.c_str()),
                        static_cast<DWORD>((dir_path.size() + 1) * sizeof(wchar_t)));
                }
                const DWORD marker = 1u;
                (void)::RegSetValueExW(
                    happ,
                    kVerbManagedMarkerName,
                    0,
                    REG_DWORD,
                    reinterpret_cast<const BYTE*>(&marker),
                    sizeof(marker));
            }
            ::RegCloseKey(happ);
        }
    } catch (...) {
    }
}

void RemoveManagedVerbTreeIfOwned(const wchar_t* cmd_sub_key, const wchar_t* shell_sub_key) noexcept {
    if (cmd_sub_key == nullptr || shell_sub_key == nullptr) {
        return;
    }

    bool cmd_was_managed = false;
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, cmd_sub_key, 0, KEY_QUERY_VALUE, &hkey) == ERROR_SUCCESS) {
        DWORD marker = 0;
        DWORD size = sizeof(marker);
        DWORD type = 0;
        const LSTATUS marker_status = ::RegQueryValueExW(
            hkey,
            kVerbManagedMarkerName,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(&marker),
            &size);
        ::RegCloseKey(hkey);

        if (marker_status == ERROR_SUCCESS && type == REG_DWORD && marker == 1u) {
            cmd_was_managed = true;
        }
    }

    if (cmd_was_managed) {
        ::RegDeleteTreeW(HKEY_CURRENT_USER, cmd_sub_key);
    }

    HKEY hshell = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            shell_sub_key,
            0,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            &hshell) == ERROR_SUCCESS) {
        if (cmd_was_managed) {
            ::RegDeleteKeyW(hshell, L"open");
        }

        DWORD shell_marker = 0;
        DWORD shell_marker_cb = sizeof(shell_marker);
        DWORD shell_marker_type = 0;
        const bool shell_was_managed =
            (::RegQueryValueExW(
                 hshell,
                 kVerbManagedMarkerName,
                 nullptr,
                 &shell_marker_type,
                 reinterpret_cast<LPBYTE>(&shell_marker),
                 &shell_marker_cb) == ERROR_SUCCESS &&
             shell_marker_type == REG_DWORD &&
             shell_marker == 1u);

        if (shell_was_managed) {
            ::RegDeleteValueW(hshell, nullptr);
            ::RegDeleteValueW(hshell, kVerbManagedMarkerName);
        }

        bool delete_empty_shell_key = false;
        if (cmd_was_managed || shell_was_managed) {
            DWORD subkey_count = 0;
            DWORD value_count = 0;
            if (::RegQueryInfoKeyW(
                    hshell,
                    nullptr,
                    nullptr,
                    nullptr,
                    &subkey_count,
                    nullptr,
                    nullptr,
                    &value_count,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr) == ERROR_SUCCESS &&
                subkey_count == 0 &&
                value_count == 0) {
                delete_empty_shell_key = true;
            }
        }

        ::RegCloseKey(hshell);

        if (delete_empty_shell_key) {
            ::RegDeleteKeyW(HKEY_CURRENT_USER, shell_sub_key);
        }
    }
}

void UnregisterDirectoryAndDriveShellVerbsOnShutdown() noexcept {
    // When LiteShell is actively installed as the persistent HKCU Winlogon\Shell, keep the
    // Directory/Drive verb delegation intact across normal Host restarts/logouts; Watchdog's
    // ShellInstaller cleans them on --uninstall / --restore-explorer / crash fallback.
    if (IsLiteShellInstalledAsWinlogonShell()) {
        return;
    }
    RemoveManagedVerbTreeIfOwned(
        L"Software\\Classes\\Directory\\shell\\open\\command",
        L"Software\\Classes\\Directory\\shell");
    RemoveManagedVerbTreeIfOwned(
        L"Software\\Classes\\Drive\\shell\\open\\command",
        L"Software\\Classes\\Drive\\shell");
    RemoveManagedVerbTreeIfOwned(
        L"Software\\Classes\\CompressedFolder\\shell\\open\\command",
        L"Software\\Classes\\CompressedFolder\\shell");

    constexpr wchar_t kExplorerAppPathSubKey[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\explorer.exe";
    HKEY happ = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kExplorerAppPathSubKey, 0, KEY_QUERY_VALUE, &happ) == ERROR_SUCCESS) {
        DWORD marker = 0;
        DWORD marker_cb = sizeof(marker);
        DWORD marker_type = 0;
        const bool is_managed =
            (::RegQueryValueExW(
                 happ,
                 kVerbManagedMarkerName,
                 nullptr,
                 &marker_type,
                 reinterpret_cast<LPBYTE>(&marker),
                 &marker_cb) == ERROR_SUCCESS &&
             marker_type == REG_DWORD &&
             marker == 1u);
        ::RegCloseKey(happ);
        if (is_managed) {
            (void)::RegDeleteTreeW(HKEY_CURRENT_USER, kExplorerAppPathSubKey);
        }
    }
}

// ============================================================================
// Per-Window Bundle (FileExplorerWindow + Part B Views, Search & Preview Host)
// ============================================================================

struct ManagedExplorerWindowBundle {
    std::shared_ptr<ThisPcDrivesView> this_pc_view;
    std::shared_ptr<RecycleBinView> recycle_bin_view;
    std::unique_ptr<DualTrackSearchEngine> search_engine;
    std::shared_ptr<PreviewPaneHost> preview_pane;
    // Declared last so C++ reverse-order destruction destroys FileExplorerWindow first
    // (before this_pc_view, recycle_bin_view, search_engine, preview_pane).
    std::unique_ptr<FileExplorerWindow> window;
};

// ============================================================================
// FileManagerModule Implementation
// ============================================================================

class FileManagerModule final : public IShellModule {
public:
    FileManagerModule() = default;
    ~FileManagerModule() override {
        Shutdown();
    }

    std::string_view GetModuleId() const noexcept override {
        return "LiteShell.Module.FileManager";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        ctx_ = ctx;

        // Permanently anchor LiteShell.Host.exe working directory to System32
        FileExplorerWindow::LockProcessWorkingDirectoryToSystem32();

        state_store_.Initialize(ctx_.configCenter);
        drag_drop_engine_.Initialize(ctx_.fileOpEngine, ctx_.pinnedMgr, ctx_.eventBus);
        tab_drag_ghost_.Initialize(ctx_.renderEngine, ctx_.brushFontCache, ctx_.themeManager);

        if (ctx_.eventBus) {
            nav_select_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestNavigateAndSelectEvent>(
                [this](const events::RequestNavigateAndSelectEvent& ev) {
                    HandleNavigateAndSelectEvent(ev);
                });

            theme_sub_ = ctx_.eventBus->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
                [this](const events::ThemeAndMaterialChangedEvent& ev) {
                    if (ev.materialChanged || ev.uiPaletteChanged) {
                        tab_drag_ghost_.OnThemeChanged();
                        for (auto& bundle : windows_) {
                            if (bundle && bundle->window) {
                                bundle->window->ApplyThemeAndMaterial();
                            }
                        }
                        ScheduleBlurBudgetReconcile(16u);
                    }
                    if (ev.shortcutArrowChanged) {
                        for (auto& bundle : windows_) {
                            if (bundle && bundle->window) {
                                bundle->window->RefreshActiveView();
                            }
                        }
                    }
                });

            workspace_sub_ = ctx_.eventBus->SubscribeScoped<events::WorkspaceStateChangedEvent>(
                [this](const events::WorkspaceStateChangedEvent&) {
                    ScheduleBlurBudgetReconcile(30u);
                });

            occlusion_sub_ = ctx_.eventBus->SubscribeScoped<events::MonitorOcclusionChangedEvent>(
                [this](const events::MonitorOcclusionChangedEvent&) {
                    ScheduleBlurBudgetReconcile(30u);
                });

            display_topology_sub_ = ctx_.eventBus->SubscribeScoped<events::DisplayTopologyChangedEvent>(
                [this](const events::DisplayTopologyChangedEvent&) {
                    ScheduleBlurBudgetReconcile(50u);
                });

            device_lost_sub_ = ctx_.eventBus->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
                [this](const events::D2DDeviceLostRecoveredEvent&) {
                    tab_drag_ghost_.OnDeviceLostRecovered();
                    for (auto& bundle : windows_) {
                        if (bundle && bundle->window) {
                            bundle->window->OnDeviceLostRecovered();
                        }
                    }
                });

            // Note: Each FileExplorerWindow already subscribes to ShellViewOptionsChangedEvent &
            // DesktopNamespaceChangedEvent to refresh its active DirectoryEnumerator once; here we
            // only refresh active custom Recycle Bin views when view options change.
            view_options_sub_ = ctx_.eventBus->SubscribeScoped<events::ShellViewOptionsChangedEvent>(
                [this](const events::ShellViewOptionsChangedEvent&) {
                    for (auto& bundle : windows_) {
                        if (bundle && bundle->recycle_bin_view &&
                            bundle->recycle_bin_view->GetHost() != nullptr &&
                            bundle->recycle_bin_view->IsEffectivelyVisible()) {
                            bundle->recycle_bin_view->RefreshRecycleBinAsync();
                        }
                    }
                });
        }

        if (ctx_.shellHooks != nullptr) {
            shell_hooks_observer_id_ = ctx_.shellHooks->AddEventObserver(
                [this](const os::ShellWindowEvent& ev) {
                    OnShellWindowEventForBlurBudget(ev);
                });
        }

        initialized_ = true;
        return true;
    }

    void Start() override {
        if (!initialized_) {
            return;
        }

        // Register CLSID_ShellWindows on the background STA thread and delegate Directory/Drive open verbs.
        if (ctx_.threadPool) {
            RegisterShellWindowsOnSta();
            RegisterDirectoryAndDriveShellVerbs();
            ThisPcDrivesView::WarmUpLocalDrivesCacheAsync(ctx_.threadPool);
            shell_view::ThisPcNamespaceManager::RefreshAsync(ctx_.threadPool, ctx_.eventBus, nullptr, true);
            shell_view::PortableDeviceManager::RefreshAsync(ctx_.threadPool, ctx_.eventBus, nullptr, true);
            verbs_registered_ = true;
        }
    }

    void OnConfigReloaded(ConfigReloadDomain domainMask) override {
        // Theme/material updates are handled via ThemeAndMaterialChangedEvent so wallpaper or
        // shortcut-arrow edits never tear down FileExplorerWindow's DWM frosted glass backdrop.
        if (HasReloadDomain(domainMask, ConfigReloadDomain::Config)) {
            for (auto& bundle : windows_) {
                if (bundle && bundle->window) {
                    bundle->window->RefreshActiveView();
                }
            }
        }
    }

    void TrimResources() override {
        state_store_.FlushIfDue();
        if (ctx_.texturePool) {
            ctx_.texturePool->TrimDynamicPool(windows_.empty() ? 0 : (16 * 1024 * 1024));
            if (windows_.empty()) {
                ctx_.texturePool->TrimSharedTypePool(0);
            }
        }
    }

    void Shutdown() noexcept override {
        if (!initialized_) {
            return;
        }
        initialized_ = false;

        nav_select_sub_.Reset();
        theme_sub_.Reset();
        workspace_sub_.Reset();
        occlusion_sub_.Reset();
        display_topology_sub_.Reset();
        device_lost_sub_.Reset();
        view_options_sub_.Reset();

        if (ctx_.shellHooks != nullptr && shell_hooks_observer_id_ != 0) {
            ctx_.shellHooks->RemoveEventObserver(shell_hooks_observer_id_);
            shell_hooks_observer_id_ = 0;
        }
        DestroyBlurReconcileTimerWindow();

        RevokeShellWindowsOnSta();
        if (verbs_registered_) {
            UnregisterDirectoryAndDriveShellVerbsOnShutdown();
            verbs_registered_ = false;
        }

        (void)EndCustomSnapSession(PointI{}, true);
        RestoreCloakedSingleTabSourceIfAny(false);
        ClearAllExternalTabMergePreviews();
        tab_drag_ghost_.Shutdown();

        auto closing_bundles = std::move(windows_);
        windows_.clear();
        for (auto& bundle : closing_bundles) {
            if (!bundle) {
                continue;
            }
            if (bundle->window) {
                bundle->window->SetOnWindowClosed(nullptr);
                bundle->window->SetOnBlurBudgetStateChanged(nullptr);
            }
            if (bundle->preview_pane) {
                bundle->preview_pane->Shutdown();
            }
            if (bundle->search_engine) {
                bundle->search_engine->Shutdown();
            }
            if (bundle->recycle_bin_view) {
                bundle->recycle_bin_view->Shutdown();
            }
            if (bundle->this_pc_view) {
                bundle->this_pc_view->Shutdown();
            }
            if (bundle->window) {
                bundle->window->CloseAndDestroy();
            }
        }

        drag_drop_engine_.Shutdown();
        state_store_.Shutdown();
    }

private:
    void RegisterShellWindowsOnSta() {
        if (!ctx_.threadPool) {
            return;
        }
        ctx_.threadPool->SubmitSta([this]() {
            if (shell_windows_cookie_ != 0) {
                return;
            }
            // Evict any stale rundll32.exe holding CLSID_ShellWindows ({9ba05972-...}) in this session.
            {
                DWORD self_session = 0;
                (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &self_session);
                using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
                HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
                auto nt_query_proc = ntdll
                    ? reinterpret_cast<NtQueryInformationProcessFn>(
                          ::GetProcAddress(ntdll, "NtQueryInformationProcess"))
                    : nullptr;
                if (nt_query_proc != nullptr) {
                    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                    if (snap != INVALID_HANDLE_VALUE) {
                        PROCESSENTRY32W pe{};
                        pe.dwSize = sizeof(pe);
                        if (::Process32FirstW(snap, &pe)) {
                            do {
                                if (::_wcsicmp(pe.szExeFile, L"rundll32.exe") != 0) {
                                    continue;
                                }
                                DWORD sid = 0;
                                if (!::ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid != self_session) {
                                    continue;
                                }
                                HANDLE hp = ::OpenProcess(
                                    PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                                    FALSE,
                                    pe.th32ProcessID);
                                if (hp == nullptr) {
                                    continue;
                                }
                                std::vector<uint8_t> buf(4096);
                                ULONG ret_len = 0;
                                // ProcessCommandLineInformation = 60
                                const LONG st = nt_query_proc(
                                    hp, 60u, buf.data(), static_cast<ULONG>(buf.size()), &ret_len);
                                if (st >= 0) {
                                    struct UnicodeStr {
                                        USHORT Length;
                                        USHORT MaximumLength;
                                        PWSTR Buffer;
                                    };
                                    const auto* us = reinterpret_cast<const UnicodeStr*>(buf.data());
                                    if (us->Buffer != nullptr && us->Length > 0) {
                                        std::wstring cmd(us->Buffer, us->Length / sizeof(wchar_t));
                                        for (wchar_t& ch : cmd) {
                                            ch = static_cast<wchar_t>(::towlower(ch));
                                        }
                                        if (cmd.find(L"{9ba05972-f6a8-11cf-a442-00a0c90a8f39}") !=
                                            std::wstring::npos) {
                                            (void)::TerminateProcess(hp, 0);
                                            (void)::WaitForSingleObject(hp, 500);
                                        }
                                    }
                                }
                                ::CloseHandle(hp);
                            } while (::Process32NextW(snap, &pe));
                        }
                        ::CloseHandle(snap);
                    }
                }
            }
            if (!shell_windows_dummy_hwnd_) {
                shell_windows_dummy_hwnd_ = ::CreateWindowExW(
                    0,
                    L"Static",
                    L"LiteShell_ShellWindowsStub",
                    WS_POPUP,
                    0,
                    0,
                    0,
                    0,
                    HWND_MESSAGE,
                    nullptr,
                    ::GetModuleHandleW(nullptr),
                    nullptr);
            }

            auto* factory = new (std::nothrow)
                ShellWindowsClassFactory(ctx_.eventBus, ctx_.threadPool, shell_windows_dummy_hwnd_);
            if (!factory) {
                return;
            }
            DWORD cookie = 0;
            const HRESULT hr = ::CoRegisterClassObject(
                CLSID_ShellWindows,
                factory,
                CLSCTX_LOCAL_SERVER,
                REGCLS_MULTIPLEUSE,
                &cookie);
            factory->Release();

            if (SUCCEEDED(hr)) {
                shell_windows_cookie_ = cookie;
            }
        });
    }

    void RevokeShellWindowsOnSta() noexcept {
        if (!ctx_.threadPool || shell_windows_cookie_ == 0) {
            return;
        }
        ctx_.threadPool->InvokeStaSync([this]() {
            if (shell_windows_cookie_ != 0) {
                ::CoRevokeClassObject(shell_windows_cookie_);
                shell_windows_cookie_ = 0;
            }
            if (shell_windows_dummy_hwnd_ && ::IsWindow(shell_windows_dummy_hwnd_)) {
                ::DestroyWindow(shell_windows_dummy_hwnd_);
                shell_windows_dummy_hwnd_ = nullptr;
            }
        });
    }

    [[nodiscard]] std::wstring ResolveDefaultStartPath() const {
        if (ctx_.configCenter) {
            const auto fm_cfg = ctx_.configCenter->GetConfig().file_manager;
            if (fm_cfg.default_start_page == "desktop") {
                return shell_view::kVirtualPathDesktop;
            }
            if (fm_cfg.default_start_page == "custom_path" && !fm_cfg.custom_start_path.empty()) {
                return fm_cfg.custom_start_path;
            }
        }
        return shell_view::kVirtualPathThisPc;
    }

    void HandleNavigateAndSelectEvent(const events::RequestNavigateAndSelectEvent& ev) {
        ParsedExplorerCommand parsed = ParseExplorerCommandSyntax(
            ev.folderOrVirtualPath,
            ev.selectItemPaths,
            ev.forceNewWindow);

        if (parsed.select_item_paths.empty() && !parsed.folder_or_virtual_path.empty()) {
            const std::wstring_view raw_p = parsed.folder_or_virtual_path;
            const size_t host_len = std::wstring_view(kHostExecutableName).size();
            const bool is_host_exe =
                EqualsCaseInsensitiveAsciiW(raw_p, kHostExecutableName) ||
                (raw_p.size() > host_len &&
                 (raw_p[raw_p.size() - host_len - 1] == L'\\' ||
                  raw_p[raw_p.size() - host_len - 1] == L'/') &&
                 EqualsCaseInsensitiveAsciiW(raw_p.substr(raw_p.size() - host_len), kHostExecutableName));
            if (is_host_exe) {
                parsed.folder_or_virtual_path.clear();
            }
        }

        if (parsed.folder_or_virtual_path.empty()) {
            parsed.folder_or_virtual_path = ResolveDefaultStartPath();
        }

        bool open_externally = false;
        parsed.folder_or_virtual_path = ResolveShellNamespaceFolderIfApplicable(
            parsed.folder_or_virtual_path,
            ctx_.desktopModel,
            &open_externally);

        if (open_externally || IsExternalSystemShellPath(parsed.folder_or_virtual_path)) {
            os::ProcessLauncher::OpenUriAsync(
                parsed.folder_or_virtual_path,
                nullptr,
                ev.preferredMonitor);
            return;
        }

        // Prune any closed windows first
        std::erase_if(windows_, [](const std::unique_ptr<ManagedExplorerWindowBundle>& b) {
            return !b || !b->window || !b->window->IsValid();
        });

        // 1. Check if any existing window already has a non-search tab open to this exact directory.
        //    Prefer a window whose active tab already matches, falling back to any matching tab.
        if (!parsed.force_new_window && !windows_.empty()) {
            auto find_matching_window = [&](bool active_tab_only) -> std::optional<size_t> {
                for (size_t i = 0; i < windows_.size(); ++i) {
                    const auto* tab_bar = windows_[i]->window->GetTabBar();
                    if (!tab_bar) {
                        continue;
                    }
                    if (active_tab_only) {
                        const auto* active = tab_bar->GetActiveTab();
                        if (active && !HasNonWhitespace(active->search_query) &&
                            IsSameNormalizedFolderPath(active->current_path, parsed.folder_or_virtual_path)) {
                            return i;
                        }
                    } else {
                        for (const auto& tab : tab_bar->GetTabs()) {
                            if (!HasNonWhitespace(tab.search_query) &&
                                IsSameNormalizedFolderPath(tab.current_path, parsed.folder_or_virtual_path)) {
                                return i;
                            }
                        }
                    }
                }
                return std::nullopt;
            };

            std::optional<size_t> matched_idx = find_matching_window(true);
            if (!matched_idx.has_value()) {
                matched_idx = find_matching_window(false);
            }
            if (matched_idx.has_value()) {
                PromoteBundleToMruFront(*matched_idx);
                windows_.front()->window->NavigateAndSelect(
                    parsed.folder_or_virtual_path,
                    parsed.select_item_paths,
                    false);
                return;
            }
        }

        // 2. Different folder (or explicit forceNewWindow): spawn an independent FileExplorerWindow
        //    instead of merging into an unrelated existing window's tab bar.
        CreateAndShowExplorerWindow(
            parsed.folder_or_virtual_path,
            parsed.select_item_paths,
            std::nullopt,
            std::nullopt,
            std::nullopt,
            ev.preferredMonitor);
    }

    void PromoteBundleToMruFront(size_t index) {
        if (index == 0 || index >= windows_.size()) {
            return;
        }
        auto picked = std::move(windows_[index]);
        windows_.erase(windows_.begin() + static_cast<ptrdiff_t>(index));
        windows_.insert(windows_.begin(), std::move(picked));
    }

    void PrepareAllWindowsForDriveEject(wchar_t drive_letter) {
        // Step 1: Internal Handle Automatic Yielding
        // Redirect all tabs on drive_letter (and any sibling partitions sharing the same
        // physical/virtual disk, e.g. multi-partition VHD/VHDX) back to "This PC", stop
        // directory watchers, and unload any active preview handler on those drives.
        const std::vector<wchar_t> target_drives =
            os::DriveStorageUtils::EnumerateSiblingDriveLettersOnSameDisk(drive_letter);
        for (wchar_t drv : target_drives) {
            for (auto& bundle : windows_) {
                if (!bundle || !bundle->window) {
                    continue;
                }
                if (bundle->preview_pane) {
                    bundle->preview_pane->UnloadIfUnderDrive(drv);
                }
                if (auto* enumerator = bundle->window->GetDirectoryEnumerator()) {
                    if (IsPathOnDriveLetter(enumerator->GetCurrentFolderPath(), drv)) {
                        enumerator->StopWatchingAndCancel();
                    }
                }
                if (auto* tab_bar = bundle->window->GetTabBar()) {
                    (void)tab_bar->EvacuateTabsOnDrive(drv);
                }
            }
        }
    }

    FileExplorerWindow* CreateAndShowExplorerWindow(
        std::wstring initial_path,
        std::vector<std::wstring> select_items,
        std::optional<ExplorerTabState> transferred_tab,
        std::optional<RectI> explicit_normal_bounds_px = std::nullopt,
        std::optional<bool> explicit_maximized = std::nullopt,
        HMONITOR preferred_monitor = nullptr) {
        auto bundle = std::make_unique<ManagedExplorerWindowBundle>();
        bundle->window = std::make_unique<FileExplorerWindow>();
        bundle->this_pc_view = std::make_shared<ThisPcDrivesView>();
        bundle->recycle_bin_view = std::make_shared<RecycleBinView>();
        bundle->search_engine = std::make_unique<DualTrackSearchEngine>();
        bundle->preview_pane = std::make_shared<PreviewPaneHost>();

        ManagedExplorerWindowBundle* raw_bundle = bundle.get();

        // Initialize Part B Views & Search Engine
        bundle->this_pc_view->Initialize(
            ctx_.configCenter,
            ctx_.eventBus,
            ctx_.threadPool,
            ctx_.iconPipeline,
            ctx_.contextMenuHost,
            ctx_.fileOpEngine,
            ctx_.pinnedMgr,
            ctx_.desktopModel);
        bundle->this_pc_view->SetStateStore(&state_store_);
        bundle->this_pc_view->SetShowQuickAccessSection(
            state_store_.GetLayoutState().show_this_pc_quick_access);

        bundle->this_pc_view->SetOnNavigateDrive(
            [raw_bundle, this](const std::wstring& drive_root, SidebarOpenDisposition disp) {
                if (!raw_bundle->window || !raw_bundle->window->GetTabBar()) {
                    return;
                }
                const std::wstring resolved_target =
                    (ctx_.pinnedMgr != nullptr)
                        ? ctx_.pinnedMgr->ResolveQuickAccessTargetForOpen(drive_root)
                        : drive_root;
                if (disp == SidebarOpenDisposition::CurrentTab &&
                    ctx_.configCenter != nullptr &&
                    ctx_.configCenter->GetConfig().file_manager.open_folder_in_new_window) {
                    disp = SidebarOpenDisposition::NewWindow;
                }
                if (disp == SidebarOpenDisposition::NewWindow) {
                    CreateAndShowExplorerWindow(resolved_target, {}, std::nullopt);
                } else if (disp == SidebarOpenDisposition::NewForegroundTab) {
                    raw_bundle->window->GetTabBar()->AddNewTab(resolved_target, true);
                } else if (disp == SidebarOpenDisposition::NewBackgroundTab) {
                    raw_bundle->window->GetTabBar()->AddNewTab(resolved_target, false);
                } else {
                    raw_bundle->window->GetTabBar()->NavigateActiveTabTo(resolved_target);
                }
            });

        bundle->this_pc_view->SetOnPrepareDriveEject([this](wchar_t drive_letter) {
            PrepareAllWindowsForDriveEject(drive_letter);
        });

        bundle->this_pc_view->SetVisible(false);
        bundle->this_pc_view->SetOnSelectionSummaryChanged(
            [raw_bundle](const ViewportSelectionSummary& summary) {
                if (raw_bundle->window && raw_bundle->this_pc_view &&
                    raw_bundle->this_pc_view->GetHost() != nullptr &&
                    raw_bundle->this_pc_view->IsEffectivelyVisible()) {
                    if (const auto* tab_bar = raw_bundle->window->GetTabBar()) {
                        if (const auto* active_tab = tab_bar->GetActiveTab();
                            !active_tab || !IsThisPcVirtualPath(active_tab->current_path)) {
                            return;
                        }
                    }
                    raw_bundle->window->UpdateStatusSummaryFromCustomView(summary);
                }
            });

        bundle->recycle_bin_view->Initialize(
            ctx_.configCenter,
            ctx_.eventBus,
            ctx_.threadPool,
            &state_store_,
            ctx_.iconPipeline,
            ctx_.fileOpEngine,
            ctx_.desktopModel);
        bundle->recycle_bin_view->SetEmbeddedActionToolbarVisible(false);
        bundle->recycle_bin_view->SetVisible(false);

        bundle->recycle_bin_view->SetOnSelectionSummaryChanged(
            [raw_bundle](const ViewportSelectionSummary& summary) {
                if (raw_bundle->window && raw_bundle->recycle_bin_view &&
                    raw_bundle->recycle_bin_view->GetHost() != nullptr &&
                    raw_bundle->recycle_bin_view->IsEffectivelyVisible()) {
                    if (const auto* tab_bar = raw_bundle->window->GetTabBar()) {
                        if (const auto* active_tab = tab_bar->GetActiveTab();
                            !active_tab || !IsRecycleBinVirtualPath(active_tab->current_path)) {
                            return;
                        }
                    }
                    raw_bundle->window->UpdateStatusSummaryFromCustomView(summary);
                }
            });

        bundle->search_engine->Initialize(
            ctx_.threadPool,
            ctx_.eventBus,
            ctx_.configCenter);

        bundle->search_engine->SetOnSearchSnapshotReady(
            [raw_bundle](
                std::shared_ptr<const DirectorySnapshot> search_snap,
                bool is_complete) {
                if (!raw_bundle->window || !raw_bundle->window->GetFileListViewport()) {
                    return;
                }
                if (const auto* tab_bar = raw_bundle->window->GetTabBar()) {
                    if (const auto* active_tab = tab_bar->GetActiveTab()) {
                        if (IsRecycleBinVirtualPath(active_tab->current_path) ||
                            !HasNonWhitespace(active_tab->search_query)) {
                            return;
                        }
                    }
                }
                raw_bundle->window->OnSearchSnapshotDelivered(
                    std::move(search_snap),
                    is_complete);
            });

        bundle->window->SetOnSearchSortOverrideChanged(
            [raw_bundle](std::optional<std::pair<shell_view::ShellSortField, bool>> sort_override) {
                if (raw_bundle->search_engine) {
                    raw_bundle->search_engine->SetSortOverride(sort_override);
                }
            });

        // Wire FileExplorerWindow Part B Callbacks BEFORE InitializeAndShow
        bundle->preview_pane->Initialize(
            nullptr,
            ctx_.renderEngine,
            ctx_.texturePool,
            ctx_.threadPool,
            ctx_.eventBus);
        bundle->window->SetPreviewPaneWidget(bundle->preview_pane);

        bundle->window->SetSpecialPathViewRouter(
            [raw_bundle](FileExplorerWindow* wnd, const std::wstring& path) -> bool {
                if (raw_bundle->search_engine) {
                    raw_bundle->search_engine->CancelSearch();
                }

                if (raw_bundle->this_pc_view && !IsThisPcVirtualPath(path) &&
                    wnd->GetCustomCenterViewWidget() == raw_bundle->this_pc_view) {
                    raw_bundle->this_pc_view->ClearSelection();
                }
                if (raw_bundle->recycle_bin_view && !IsRecycleBinVirtualPath(path) &&
                    wnd->GetCustomCenterViewWidget() == raw_bundle->recycle_bin_view) {
                    raw_bundle->recycle_bin_view->ClearSelection();
                }

                if (IsThisPcVirtualPath(path)) {
                    if (raw_bundle->preview_pane) {
                        raw_bundle->preview_pane->UnloadCurrentPreview();
                    }
                    std::wstring tab_query;
                    if (auto* tb = wnd->GetTabBar(); tb != nullptr && tb->GetActiveTab() != nullptr) {
                        tab_query = tb->GetActiveTab()->search_query;
                    }
                    if (HasNonWhitespace(tab_query) && raw_bundle->search_engine) {
                        auto this_pc_base = std::make_shared<DirectorySnapshot>();
                        this_pc_base->folder_path = shell_view::kVirtualPathThisPc;
                        this_pc_base->status = EnumerationStatus::Empty;
                        raw_bundle->search_engine->SetBaseDirectorySnapshot(std::move(this_pc_base));
                        raw_bundle->search_engine->ExecuteQuery(std::move(tab_query), true, false);
                        return true;
                    }
                    wnd->SetCustomCenterViewWidget(raw_bundle->this_pc_view);
                    if (raw_bundle->this_pc_view) {
                        wnd->UpdateStatusSummaryFromCustomView(
                            raw_bundle->this_pc_view->ComputeSelectionSummary());
                    }
                    raw_bundle->this_pc_view->RefreshDrivesAsync();
                    return true;
                }
                if (IsRecycleBinVirtualPath(path)) {
                    if (raw_bundle->preview_pane) {
                        raw_bundle->preview_pane->UnloadCurrentPreview();
                    }
                    wnd->SetCustomCenterViewWidget(raw_bundle->recycle_bin_view);
                    if (raw_bundle->recycle_bin_view) {
                        std::wstring tab_query;
                        if (auto* tb = wnd->GetTabBar(); tb != nullptr && tb->GetActiveTab() != nullptr) {
                            tab_query = tb->GetActiveTab()->search_query;
                        }
                        raw_bundle->recycle_bin_view->SetSearchQuery(std::move(tab_query));
                        wnd->UpdateStatusSummaryFromCustomView(
                            raw_bundle->recycle_bin_view->ComputeSelectionSummary());
                    }
                    raw_bundle->recycle_bin_view->RefreshRecycleBinAsync();
                    return true;
                }

                wnd->SetCustomCenterViewWidget(nullptr);
                return false;
            });

        bundle->window->SetOnDeviceChange([raw_bundle](WPARAM wparam, LPARAM lparam) {
            if ((wparam == 0x8004 /* DBT_DEVICEREMOVECOMPLETE */ ||
                 wparam == 0x8000 /* DBT_DEVICEARRIVAL */) &&
                raw_bundle->preview_pane) {
                DWORD unit_mask = 0;
                bool is_media = false;
                const bool has_vol = (wparam == 0x8004) &&
                    os::DriveStorageUtils::TryParseDeviceChangeVolumeBroadcast(
                        lparam, unit_mask, is_media);
                const DWORD present_mask = ::GetLogicalDrives();
                for (int i = 0; i < 26; ++i) {
                    const DWORD bit = (1u << i);
                    const bool removed_letter = ((present_mask & bit) == 0);
                    const bool removed_media = (has_vol && (unit_mask & bit) != 0);
                    if (removed_letter || removed_media) {
                        raw_bundle->preview_pane->UnloadIfUnderDrive(
                            static_cast<wchar_t>(L'A' + i));
                    }
                }
            }
            if ((wparam == 0x8000 /* DBT_DEVICEARRIVAL */ ||
                 wparam == 0x8004 /* DBT_DEVICEREMOVECOMPLETE */ ||
                 wparam == 0x0007 /* DBT_DEVNODES_CHANGED */) &&
                raw_bundle->search_engine) {
                raw_bundle->search_engine->InvalidateCompletedTrack2Cache();
            }
            if (raw_bundle->this_pc_view) {
                raw_bundle->this_pc_view->OnDeviceChange(wparam, lparam);
            }
        });

        bundle->window->SetCustomViewRefreshCallback(
            [raw_bundle](const ui::Widget::Ptr& active_view) -> bool {
                if (active_view == raw_bundle->this_pc_view && raw_bundle->this_pc_view) {
                    raw_bundle->this_pc_view->RefreshDrivesAsync();
                    return true;
                }
                if (active_view == raw_bundle->recycle_bin_view && raw_bundle->recycle_bin_view) {
                    raw_bundle->recycle_bin_view->RefreshRecycleBinAsync();
                    return true;
                }
                return false;
            });

        bundle->window->SetCustomViewActionsMenuCallback(
            [raw_bundle](
                const ui::Widget::Ptr& active_view,
                const ui::PopupMenuPlacement& placement) -> bool {
                if (active_view == raw_bundle->this_pc_view && raw_bundle->this_pc_view) {
                    raw_bundle->this_pc_view->OpenToolbarActionsMenu(placement);
                    return true;
                }
                if (active_view == raw_bundle->recycle_bin_view && raw_bundle->recycle_bin_view) {
                    raw_bundle->recycle_bin_view->OpenToolbarActionsMenu(placement);
                    return true;
                }
                return false;
            });

        bundle->window->SetCustomViewPropertiesCallback(
            [raw_bundle](const ui::Widget::Ptr& active_view) -> bool {
                if (active_view == raw_bundle->this_pc_view && raw_bundle->this_pc_view) {
                    raw_bundle->this_pc_view->OpenPropertiesForSelectionOrThisPc();
                    return true;
                }
                if (active_view == raw_bundle->recycle_bin_view && raw_bundle->recycle_bin_view) {
                    raw_bundle->recycle_bin_view->OpenPropertiesForSelectionOrBin();
                    return true;
                }
                return false;
            });

        bundle->window->SetCustomViewRenameCallback(
            [raw_bundle](const ui::Widget::Ptr& active_view) -> bool {
                if (active_view == raw_bundle->this_pc_view && raw_bundle->this_pc_view) {
                    return raw_bundle->this_pc_view->BeginInlineRenameSelectedDrive();
                }
                return false;
            });

        bundle->window->SetCustomViewOleDropHitTestCallback(
            [raw_bundle](
                const ui::Widget::Ptr& active_view,
                PointF win_pos_dip,
                std::span<const std::wstring> /*dragged_files*/)
                -> std::optional<shell_view::DropTargetHitResult> {
                if (active_view == raw_bundle->this_pc_view && raw_bundle->this_pc_view) {
                    return raw_bundle->this_pc_view->HitTestOleDropTarget(win_pos_dip);
                }
                if (active_view == raw_bundle->recycle_bin_view) {
                    shell_view::DropTargetHitResult hit{};
                    hit.kind = shell_view::DropEntityKind::RecycleBinItem;
                    hit.target_path = std::wstring(shell_view::kClsidRecycleBin);
                    return hit;
                }
                return std::nullopt;
            });

        FileExplorerWindow::CustomViewCommandAdapter cmd_adapter{};
        cmd_adapter.on_recycle_empty = [raw_bundle]() {
            if (raw_bundle->recycle_bin_view) {
                raw_bundle->recycle_bin_view->EmptyRecycleBinAsync();
            }
        };
        cmd_adapter.on_recycle_restore = [raw_bundle](bool selected_only) {
            if (raw_bundle->recycle_bin_view) {
                if (selected_only) {
                    raw_bundle->recycle_bin_view->RestoreSelectedItemsAsync();
                } else {
                    raw_bundle->recycle_bin_view->RestoreAllItemsAsync();
                }
            }
        };
        cmd_adapter.on_recycle_cut = [raw_bundle]() {
            if (raw_bundle->recycle_bin_view) {
                raw_bundle->recycle_bin_view->CutSelectedItemsToClipboard();
            }
        };
        cmd_adapter.on_recycle_delete = [raw_bundle]() {
            if (raw_bundle->recycle_bin_view) {
                raw_bundle->recycle_bin_view->DeleteSelectedPermanentlyAsync();
            }
        };
        cmd_adapter.on_recycle_select_all = [raw_bundle]() {
            if (raw_bundle->recycle_bin_view) {
                raw_bundle->recycle_bin_view->SelectAll();
            }
        };
        cmd_adapter.on_recycle_clear_selection = [raw_bundle]() {
            if (raw_bundle->recycle_bin_view) {
                raw_bundle->recycle_bin_view->ClearSelection();
            }
        };
        cmd_adapter.on_recycle_invert_selection = [raw_bundle]() {
            if (raw_bundle->recycle_bin_view) {
                raw_bundle->recycle_bin_view->InvertSelection();
            }
        };
        cmd_adapter.get_recycle_sort = [raw_bundle]() -> std::pair<RecycleBinSortColumn, bool> {
            if (raw_bundle->recycle_bin_view) {
                return {
                    raw_bundle->recycle_bin_view->GetSortColumn(),
                    raw_bundle->recycle_bin_view->IsSortAscending()};
            }
            return {RecycleBinSortColumn::DateDeleted, false};
        };
        cmd_adapter.set_recycle_sort = [raw_bundle](RecycleBinSortColumn col, bool asc) {
            if (raw_bundle->recycle_bin_view) {
                raw_bundle->recycle_bin_view->SetSortOrder(col, asc);
            }
        };
        cmd_adapter.has_any_recycle_items = [raw_bundle]() -> bool {
            return raw_bundle->recycle_bin_view && raw_bundle->recycle_bin_view->HasAnyItems();
        };
        cmd_adapter.get_recycle_original_drives = [raw_bundle]() -> std::wstring {
            return raw_bundle->recycle_bin_view
                ? raw_bundle->recycle_bin_view->GetDistinctOriginalDrives()
                : std::wstring{};
        };
        cmd_adapter.can_rename_custom_selection = [raw_bundle]() -> bool {
            return raw_bundle->this_pc_view && raw_bundle->this_pc_view->CanRenameSelectedDrive();
        };
        cmd_adapter.get_selected_ejectable_drive_letter = [raw_bundle]() -> wchar_t {
            return raw_bundle->this_pc_view
                ? raw_bundle->this_pc_view->GetSelectedEjectableDriveLetter()
                : 0;
        };
        cmd_adapter.get_selected_formattable_drive_letter = [raw_bundle]() -> wchar_t {
            return raw_bundle->this_pc_view
                ? raw_bundle->this_pc_view->GetSelectedFormattableDriveLetter()
                : 0;
        };
        cmd_adapter.is_drive_ejectable = [raw_bundle](wchar_t letter) -> bool {
            if (raw_bundle->this_pc_view) {
                return raw_bundle->this_pc_view->IsDriveEjectable(letter);
            }
            const wchar_t root[4]{static_cast<wchar_t>(::towupper(letter)), L':', L'\\', L'\0'};
            const UINT dtype = ::GetDriveTypeW(root);
            return dtype == DRIVE_REMOVABLE || dtype == DRIVE_CDROM;
        };
        cmd_adapter.eject_drive = [raw_bundle](wchar_t letter) {
            if (raw_bundle->this_pc_view) {
                raw_bundle->this_pc_view->EjectDriveSafelyAsync(letter);
            } else if (raw_bundle->window && raw_bundle->window->GetSidebar()) {
                raw_bundle->window->GetSidebar()->EjectRemovableDriveAsync(letter);
            }
        };
        cmd_adapter.on_before_format_drive = [this](wchar_t letter) {
            for (const auto& b : windows_) {
                if (b && b->preview_pane) {
                    b->preview_pane->UnloadIfUnderDrive(letter);
                }
            }
        };
        bundle->window->SetCustomViewCommandAdapter(std::move(cmd_adapter));

        if (bundle->this_pc_view) {
            bundle->this_pc_view->SetOnBeforeFormatDrive([this](wchar_t letter) {
                for (const auto& b : windows_) {
                    if (b && b->preview_pane) {
                        b->preview_pane->UnloadIfUnderDrive(letter);
                    }
                }
            });
            bundle->this_pc_view->SetChromeVisibilityHooks(
                [raw_bundle]() { return raw_bundle->window ? raw_bundle->window->IsCommandBarVisible() : true; },
                [raw_bundle]() { return raw_bundle->window ? raw_bundle->window->IsNavPaneVisible() : true; },
                [raw_bundle](bool show) {
                    if (raw_bundle->window) raw_bundle->window->SetShowCommandBar(show);
                },
                [raw_bundle](bool show) {
                    if (raw_bundle->window) raw_bundle->window->SetShowNavPane(show);
                });
            bundle->this_pc_view->SetQuickAccessVisibilityHooks(
                [raw_bundle]() {
                    return raw_bundle->window ? raw_bundle->window->IsThisPcQuickAccessVisible() : true;
                },
                [raw_bundle](bool show) {
                    if (raw_bundle->window) raw_bundle->window->SetShowThisPcQuickAccess(show);
                });
            bundle->window->SetOnShowThisPcQuickAccessChanged([this](bool show) {
                for (const auto& b : windows_) {
                    if (!b) {
                        continue;
                    }
                    if (b->this_pc_view) {
                        b->this_pc_view->SetShowQuickAccessSection(show);
                    }
                    if (b->window && b->window->IsThisPcQuickAccessVisible() != show) {
                        b->window->SetShowThisPcQuickAccess(show, false);
                    }
                }
            });
            bundle->window->SetOnCloudNavVisibilityChanged([this, raw_bundle]() {
                for (const auto& b : windows_) {
                    if (!b || b.get() == raw_bundle || !b->window) {
                        continue;
                    }
                    b->window->RefreshNavSidebarCloudVisibility();
                }
            });
            auto sync_this_pc_drive_visibility = [this]() {
                for (const auto& b : windows_) {
                    if (!b) {
                        continue;
                    }
                    if (b->this_pc_view) {
                        b->this_pc_view->RefreshDrivesAsync();
                    }
                    if (b->window) {
                        b->window->RefreshNavSidebarCloudVisibility();
                    }
                }
            };
            bundle->this_pc_view->SetOnThisPcDriveVisibilityChanged(sync_this_pc_drive_visibility);
            bundle->window->SetOnThisPcDriveVisibilityChanged(std::move(sync_this_pc_drive_visibility));
        }
        if (bundle->recycle_bin_view) {
            bundle->recycle_bin_view->SetChromeVisibilityHooks(
                [raw_bundle]() { return raw_bundle->window ? raw_bundle->window->IsCommandBarVisible() : true; },
                [raw_bundle]() { return raw_bundle->window ? raw_bundle->window->IsNavPaneVisible() : true; },
                [raw_bundle](bool show) {
                    if (raw_bundle->window) raw_bundle->window->SetShowCommandBar(show);
                },
                [raw_bundle](bool show) {
                    if (raw_bundle->window) raw_bundle->window->SetShowNavPane(show);
                });
            bundle->recycle_bin_view->SetOnSortChanged([raw_bundle](RecycleBinSortColumn, bool) {
                if (raw_bundle->window) {
                    raw_bundle->window->SyncCommandBarState();
                }
            });
        }

        bundle->window->SetOnPreviewTargetChanged(
            [raw_bundle](const std::wstring& selected_path, bool pane_open) {
                if (raw_bundle->preview_pane) {
                    raw_bundle->preview_pane->UpdatePreviewTarget(selected_path, pane_open);
                }
            });

        bundle->window->SetOnSearchCacheInvalidate([raw_bundle]() {
            if (raw_bundle->search_engine) {
                raw_bundle->search_engine->InvalidateCompletedTrack2Cache();
            }
        });

        bundle->window->SetOnSearchQueryDispatched(
            [raw_bundle](
                const std::wstring& folder_path,
                const std::wstring& query,
                bool committed,
                bool preserve_view_anchor) {
                if (!raw_bundle->search_engine || !raw_bundle->window) {
                    return;
                }

                // Route virtual views ("This PC" / "Recycle Bin") explicitly:
                // - "This PC" runs DualTrackSearchEngine across all ready local drives when querying,
                //   and restores ThisPcDrivesView when the search query is cleared.
                // - "Recycle Bin" filters RecycleBinView in-memory without touching DualTrackSearchEngine.
                if (IsThisPcVirtualPath(folder_path)) {
                    if (!HasNonWhitespace(query)) {
                        raw_bundle->search_engine->CancelSearch();
                        raw_bundle->window->OnSearchSnapshotDelivered(nullptr, true);
                        raw_bundle->window->SetCustomCenterViewWidget(raw_bundle->this_pc_view);
                        if (raw_bundle->this_pc_view) {
                            raw_bundle->window->UpdateStatusSummaryFromCustomView(
                                raw_bundle->this_pc_view->ComputeSelectionSummary());
                            raw_bundle->this_pc_view->RefreshDrivesAsync();
                        }
                        return;
                    }
                    auto prev_base = raw_bundle->search_engine->GetBaseDirectorySnapshot();
                    if (!prev_base || !IsThisPcVirtualPath(prev_base->folder_path)) {
                        auto this_pc_base = std::make_shared<DirectorySnapshot>();
                        this_pc_base->folder_path = shell_view::kVirtualPathThisPc;
                        this_pc_base->status = EnumerationStatus::Empty;
                        raw_bundle->search_engine->SetBaseDirectorySnapshot(std::move(this_pc_base));
                    }
                    raw_bundle->search_engine->ExecuteQuery(query, committed, preserve_view_anchor);
                    return;
                }
                if (IsRecycleBinVirtualPath(folder_path)) {
                    raw_bundle->search_engine->CancelSearch();
                    if (raw_bundle->window->GetCustomCenterViewWidget() != raw_bundle->recycle_bin_view) {
                        raw_bundle->window->SetCustomCenterViewWidget(raw_bundle->recycle_bin_view);
                    }
                    if (raw_bundle->recycle_bin_view) {
                        raw_bundle->recycle_bin_view->SetSearchQuery(query);
                    }
                    return;
                }

                auto* enumerator = raw_bundle->window->GetDirectoryEnumerator();
                auto* viewport = raw_bundle->window->GetFileListViewport();
                auto* tab_bar = raw_bundle->window->GetTabBar();

                auto resolve_matching_base_snapshot = [&]() -> std::shared_ptr<const DirectorySnapshot> {
                    if (enumerator != nullptr) {
                        if (auto cur_snap = enumerator->GetCurrentSnapshot();
                            cur_snap && !cur_snap->is_search_result &&
                            IsSameNormalizedFolderPath(cur_snap->folder_path, folder_path)) {
                            return cur_snap;
                        }
                    }
                    if (tab_bar != nullptr) {
                        if (const auto* active_tab = tab_bar->GetActiveTab();
                            active_tab != nullptr && active_tab->cached_snapshot &&
                            !active_tab->cached_snapshot->is_search_result &&
                            IsSameNormalizedFolderPath(active_tab->cached_snapshot->folder_path, folder_path)) {
                            return active_tab->cached_snapshot;
                        }
                    }
                    if (viewport != nullptr) {
                        if (auto vp_snap = viewport->GetSnapshot();
                            vp_snap && !vp_snap->is_search_result &&
                            IsSameNormalizedFolderPath(vp_snap->folder_path, folder_path)) {
                            return vp_snap;
                        }
                    }
                    if (auto engine_base = raw_bundle->search_engine->GetBaseDirectorySnapshot();
                        engine_base && !engine_base->is_search_result &&
                        IsSameNormalizedFolderPath(engine_base->folder_path, folder_path)) {
                        return engine_base;
                    }
                    return nullptr;
                };

                if (!HasNonWhitespace(query)) {
                    raw_bundle->search_engine->CancelSearch();
                    raw_bundle->window->OnSearchSnapshotDelivered(nullptr, true);
                    raw_bundle->window->SetCustomCenterViewWidget(nullptr);
                    if (viewport != nullptr) {
                        if (auto base_snap = resolve_matching_base_snapshot()) {
                            viewport->BindSnapshot(std::move(base_snap), true);
                        }
                    }
                    return;
                }

                if (auto base_snap = resolve_matching_base_snapshot()) {
                    raw_bundle->search_engine->SetBaseDirectorySnapshot(std::move(base_snap));
                } else {
                    auto prev_base = raw_bundle->search_engine->GetBaseDirectorySnapshot();
                    if (!prev_base ||
                        !IsSameNormalizedFolderPath(prev_base->folder_path, folder_path)) {
                        auto empty_base = std::make_shared<DirectorySnapshot>();
                        empty_base->folder_path =
                            DirectoryEnumerator::NormalizeDirectoryPath(folder_path);
                        empty_base->status = EnumerationStatus::Empty;
                        raw_bundle->search_engine->SetBaseDirectorySnapshot(std::move(empty_base));
                    }
                }
                raw_bundle->search_engine->ExecuteQuery(query, committed, preserve_view_anchor);
            });

        bundle->window->SetOnOpenNewWindow(
            [this](std::wstring path, std::optional<ExplorerTabState> tab) {
                CreateAndShowExplorerWindow(std::move(path), {}, std::move(tab));
            });

        bundle->window->SetOnWindowClosed([this](FileExplorerWindow* closed_wnd) {
            CloseWindowBundle(closed_wnd);
        });

        bundle->window->SetOnBlurBudgetStateChanged([this]() {
            ScheduleBlurBudgetReconcile();
        });

        bundle->window->SetOnDetachedTabDragUpdate(
            [this](FileExplorerWindow* src_wnd, const TabDragPreviewInfo& info) {
                HandleDetachedTabDragUpdate(src_wnd, info);
            });

        bundle->window->SetOnDetachedTabDragEnd(
            [this](
                FileExplorerWindow* src_wnd,
                size_t tab_index,
                PointI cursor_screen_px,
                float anchor_ratio_x,
                float anchor_ratio_y,
                bool cancelled) {
                HandleDetachedTabDragEnd(
                    src_wnd,
                    tab_index,
                    cursor_screen_px,
                    anchor_ratio_x,
                    anchor_ratio_y,
                    cancelled);
            });

        if (initial_path.empty() && !transferred_tab.has_value()) {
            initial_path = ResolveDefaultStartPath();
        }
        if (!initial_path.empty()) {
            bool open_ext = false;
            initial_path = ResolveShellNamespaceFolderIfApplicable(
                initial_path,
                ctx_.desktopModel,
                &open_ext);
            if (open_ext) {
                initial_path = shell_view::kVirtualPathThisPc;
            }
        }

        if (!bundle->window->InitializeAndShow(
                ctx_,
                &state_store_,
                &drag_drop_engine_,
                std::move(initial_path),
                std::move(select_items),
                std::move(transferred_tab),
                explicit_normal_bounds_px,
                explicit_maximized,
                preferred_monitor)) {
            return nullptr;
        }

        // Wire cross-window drive eject & synchronous preview lock release hooks once UI tree is built
        if (auto* sidebar = bundle->window->GetSidebar()) {
            sidebar->SetOnBeforeEjectDrive([this](wchar_t drive_letter) {
                PrepareAllWindowsForDriveEject(drive_letter);
            });
            sidebar->SetOnBeforeFormatDrive([this](wchar_t letter) {
                for (const auto& b : windows_) {
                    if (b && b->preview_pane) {
                        b->preview_pane->UnloadIfUnderDrive(letter);
                    }
                }
            });
        }
        if (auto* viewport = bundle->window->GetFileListViewport()) {
            viewport->SetOnBeforeFileMutation(
                [raw_bundle](std::span<const std::wstring> target_paths) {
                    if (raw_bundle->preview_pane) {
                        raw_bundle->preview_pane->UnloadIfMatchingAnyPath(target_paths);
                    }
                });
        }
        if (auto* addr_bar = bundle->window->GetAddressBar()) {
            addr_bar->SetOnRecycleBinEmptyClicked([raw_bundle]() {
                if (raw_bundle->recycle_bin_view) {
                    raw_bundle->recycle_bin_view->EmptyRecycleBinAsync();
                }
            });
            addr_bar->SetOnRecycleBinRestoreClicked([raw_bundle]() {
                if (raw_bundle->recycle_bin_view) {
                    const auto sum = raw_bundle->recycle_bin_view->ComputeSelectionSummary();
                    if (sum.selected_count > 0) {
                        raw_bundle->recycle_bin_view->RestoreSelectedItemsAsync();
                    } else {
                        raw_bundle->recycle_bin_view->RestoreAllItemsAsync();
                    }
                }
            });
        }

        // Initialize PreviewPaneHost once parent explorer HWND exists
        bundle->preview_pane->Initialize(
            bundle->window->GetHwnd(),
            ctx_.renderEngine,
            ctx_.texturePool,
            ctx_.threadPool,
            ctx_.eventBus);

        FileExplorerWindow* created_ptr = bundle->window.get();
        windows_.insert(windows_.begin(), std::move(bundle));
        ScheduleBlurBudgetReconcile(16u);
        return created_ptr;
    }

    struct TabMergeTargetHit {
        FileExplorerWindow* target_window = nullptr;
        size_t insert_index = 0;
    };

    void ClearAllExternalTabMergePreviews(FileExplorerWindow* except = nullptr) {
        for (const auto& b : windows_) {
            if (b && b->window && b->window.get() != except) {
                b->window->SetExternalTabMergePreview(std::nullopt);
            }
        }
    }

    [[nodiscard]] events::CustomDragSnapOutcome EndCustomSnapSession(
        PointI cursor_screen_px,
        bool cancelled) noexcept {
        if (!custom_snap_session_active_) {
            return {};
        }
        custom_snap_session_active_ = false;
        events::CustomDragSnapOutcome outcome{};
        if (ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::CustomWindowSnapDragEndEvent{
                cursor_screen_px,
                cancelled,
                &outcome,
            });
        }
        return outcome;
    }

    void RestoreCloakedSingleTabSourceIfAny(bool activate) noexcept {
        if (cloaked_single_tab_drag_source_ == nullptr) {
            return;
        }
        FileExplorerWindow* wnd = std::exchange(cloaked_single_tab_drag_source_, nullptr);
        if (wnd->IsValid()) {
            (void)wnd->SetCloaked(false);
            if (activate) {
                (void)wnd->ForceActivateWindow();
            }
        }
    }

    [[nodiscard]] std::optional<TabMergeTargetHit> HitTestTopmostTabMergeTarget(
        FileExplorerWindow* excluded_source,
        PointI cursor_screen_px) const {
        if (windows_.empty()) {
            return std::nullopt;
        }

        struct ZOrderHitCtx {
            POINT pt{};
            HWND excluded_hwnd = nullptr;
            HWND ghost_hwnd = nullptr;
            HWND hit_topmost_hwnd = nullptr;
            bool blocked_by_snap_overlay = false;
        } zctx{};
        zctx.pt = POINT{cursor_screen_px.x, cursor_screen_px.y};
        zctx.excluded_hwnd = (excluded_source && excluded_source->IsValid())
            ? excluded_source->GetHwnd()
            : nullptr;
        zctx.ghost_hwnd = tab_drag_ghost_.GetGhostHwnd();

        ::EnumWindows(
            [](HWND hwnd, LPARAM lparam) -> BOOL {
                auto* c = reinterpret_cast<ZOrderHitCtx*>(lparam);
                if (hwnd == c->excluded_hwnd || hwnd == c->ghost_hwnd) {
                    return TRUE;
                }
                if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
                    return TRUE;
                }
                DWORD cloaked = 0;
                if (SUCCEEDED(::DwmGetWindowAttribute(
                        hwnd,
                        DWMWA_CLOAKED,
                        &cloaked,
                        sizeof(cloaked))) &&
                    cloaked != 0) {
                    return TRUE;
                }
                RECT rc{};
                if (::GetWindowRect(hwnd, &rc) == FALSE || !::PtInRect(&rc, c->pt)) {
                    return TRUE;
                }

                wchar_t cls_buf[64]{};
                std::wstring_view cls;
                if (::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf))) > 0) {
                    cls = cls_buf;
                }
                if (cls == L"LiteShell_SnapLayoutOverlayWnd") {
                    c->blocked_by_snap_overlay = true;
                    return FALSE;
                }
                if (cls == L"Progman" || cls == L"WorkerW") {
                    return TRUE;
                }

                const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
                const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                if ((style & WS_CHILD) != 0 || (ex_style & WS_EX_TRANSPARENT) != 0) {
                    return TRUE;
                }

                c->hit_topmost_hwnd = hwnd;
                return FALSE;
            },
            reinterpret_cast<LPARAM>(&zctx));

        if (zctx.blocked_by_snap_overlay || zctx.hit_topmost_hwnd == nullptr) {
            return std::nullopt;
        }

        for (const auto& b : windows_) {
            if (!b || !b->window || !b->window->IsValid() || b->window.get() == excluded_source) {
                continue;
            }
            if (b->window->GetHwnd() != zctx.hit_topmost_hwnd) {
                continue;
            }
            TabBarController* tb = b->window->GetTabBar();
            if (tb == nullptr) {
                return std::nullopt;
            }
            POINT client_pt{cursor_screen_px.x, cursor_screen_px.y};
            ::ScreenToClient(b->window->GetHwnd(), &client_pt);
            const PointF win_dip{
                b->window->PxToDip(client_pt.x),
                b->window->PxToDip(client_pt.y)};
            const auto ins_idx = tb->HitTestExternalTabInsertIndex(win_dip);
            if (!ins_idx.has_value()) {
                return std::nullopt;
            }
            return TabMergeTargetHit{b->window.get(), *ins_idx};
        }
        return std::nullopt;
    }

    [[nodiscard]] RectI ComputeTearOffWindowBoundsPx(
        FileExplorerWindow* source_window,
        PointI cursor_screen_px,
        float anchor_ratio_x,
        float anchor_ratio_y,
        const RectI& pre_snap_restore_px = {}) const noexcept {
        const HMONITOR mon = ::MonitorFromPoint(
            POINT{cursor_screen_px.x, cursor_screen_px.y},
            MONITOR_DEFAULTTONEAREST);
        const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(mon);

        FileManagerWindowState saved = state_store_.GetWindowState();
        float width_dip = saved.width_dip;
        float height_dip = saved.height_dip;

        if (!pre_snap_restore_px.IsEmpty()) {
            const RECT pre_rc{
                pre_snap_restore_px.left,
                pre_snap_restore_px.top,
                pre_snap_restore_px.right,
                pre_snap_restore_px.bottom,
            };
            const HMONITOR src_mon = ::MonitorFromRect(&pre_rc, MONITOR_DEFAULTTONEAREST);
            const uint32_t src_dpi = os::Win32Window::GetDpiForMonitorSafe(src_mon);
            const float w = PhysicalToDip(pre_snap_restore_px.Width(), src_dpi);
            const float h = PhysicalToDip(pre_snap_restore_px.Height(), src_dpi);
            if (w >= 320.0f && h >= 240.0f) {
                width_dip = w;
                height_dip = h;
            }
        } else if (source_window != nullptr && source_window->IsValid()) {
            HWND src_hwnd = source_window->GetHwnd();
            if (::IsZoomed(src_hwnd) != FALSE) {
                WINDOWPLACEMENT wp{};
                wp.length = sizeof(wp);
                if (::GetWindowPlacement(src_hwnd, &wp) != FALSE) {
                    const RectI nrc = os::Win32Window::FromWin32Rect(wp.rcNormalPosition);
                    if (!nrc.IsEmpty()) {
                        const float w = source_window->PxToDip(nrc.Width());
                        const float h = source_window->PxToDip(nrc.Height());
                        if (w >= 320.0f && h >= 240.0f) {
                            width_dip = w;
                            height_dip = h;
                        }
                    }
                }
            } else {
                const RectF src_dip = source_window->PxToDipRect(source_window->GetWindowBounds());
                if (src_dip.Width() >= 320.0f && src_dip.Height() >= 240.0f) {
                    width_dip = src_dip.Width();
                    height_dip = src_dip.Height();
                }
            }
        }

        int32_t w_px = (std::max)(320, DipToPhysical(width_dip, dpi));
        int32_t h_px = (std::max)(240, DipToPhysical(height_dip, dpi));
        const int32_t ghost_w_px = (std::max)(96, DipToPhysical(TabDraggerWidthDip(), dpi));
        const int32_t ghost_h_px = (std::max)(24, DipToPhysical(TabDraggerHeightDip(), dpi));
        const int32_t ghost_left = cursor_screen_px.x -
            static_cast<int32_t>(std::lround(static_cast<float>(ghost_w_px) * std::clamp(anchor_ratio_x, 0.02f, 0.98f)));
        const int32_t ghost_top = cursor_screen_px.y -
            static_cast<int32_t>(std::lround(static_cast<float>(ghost_h_px) * std::clamp(anchor_ratio_y, 0.02f, 0.98f)));

        int32_t pos_x = ghost_left - DipToPhysical(10.0f, dpi);
        int32_t pos_y = ghost_top - DipToPhysical(TabBarController::kTabTopMarginDip, dpi);

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (mon != nullptr && ::GetMonitorInfoW(mon, &mi) != FALSE) {
            const int32_t work_w = (std::max)(320, static_cast<int32_t>(mi.rcWork.right - mi.rcWork.left));
            const int32_t work_h = (std::max)(240, static_cast<int32_t>(mi.rcWork.bottom - mi.rcWork.top));
            w_px = std::clamp(w_px, 320, work_w);
            h_px = std::clamp(h_px, 240, work_h);
            const int32_t min_vis_x = (std::min)(w_px, DipToPhysical(120.0f, dpi));
            const int32_t min_vis_y = (std::min)(
                h_px,
                DipToPhysical(TabBarController::kTabBarHeightDip, dpi));
            pos_x = std::clamp(
                pos_x,
                static_cast<int32_t>(mi.rcWork.left) - w_px + min_vis_x,
                static_cast<int32_t>(mi.rcWork.right) - min_vis_x);
            pos_y = std::clamp(
                pos_y,
                static_cast<int32_t>(mi.rcWork.top),
                static_cast<int32_t>(mi.rcWork.bottom) - min_vis_y);
        }
        return RectI::FromXYWH(pos_x, pos_y, w_px, h_px);
    }

    [[nodiscard]] static constexpr float TabDraggerWidthDip() noexcept {
        return TabDragGhostWindow::kGhostWidthDip;
    }

    [[nodiscard]] static constexpr float TabDraggerHeightDip() noexcept {
        return TabDragGhostWindow::kGhostHeightDip;
    }

    void HandleDetachedTabDragUpdate(
        FileExplorerWindow* source_window,
        const TabDragPreviewInfo& info) {
        if (source_window == nullptr || !source_window->IsValid()) {
            return;
        }

        TabBarController* src_tb = source_window->GetTabBar();
        if (src_tb != nullptr && src_tb->GetTabCount() == 1 &&
            cloaked_single_tab_drag_source_ != source_window) {
            RestoreCloakedSingleTabSourceIfAny(false);
            (void)source_window->SetCloaked(true);
            cloaked_single_tab_drag_source_ = source_window;
        }

        if (!custom_snap_session_active_) {
            custom_snap_session_active_ = true;
            if (ctx_.eventBus != nullptr) {
                ctx_.eventBus->Publish(events::CustomWindowSnapDragBeginEvent{
                    info.cursor_screen_px,
                });
            }
        }

        const auto hit = HitTestTopmostTabMergeTarget(source_window, info.cursor_screen_px);
        if (ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::CustomWindowSnapDragUpdateEvent{
                info.cursor_screen_px,
                hit.has_value(),
            });
        }

        if (hit.has_value()) {
            ClearAllExternalTabMergePreviews(hit->target_window);
            hit->target_window->SetExternalTabMergePreview(ExternalTabMergePreview{
                hit->insert_index,
                info.icon_glyph,
                info.title,
            });
            tab_drag_ghost_.Dismiss();
        } else {
            ClearAllExternalTabMergePreviews();
            tab_drag_ghost_.ShowOrUpdate(info);
        }
    }

    void HandleDetachedTabDragEnd(
        FileExplorerWindow* source_window,
        size_t tab_index,
        PointI cursor_screen_px,
        float anchor_ratio_x,
        float anchor_ratio_y,
        bool cancelled) {
        tab_drag_ghost_.Dismiss();

        if (cancelled || source_window == nullptr || !source_window->IsValid()) {
            (void)EndCustomSnapSession(cursor_screen_px, true);
            ClearAllExternalTabMergePreviews();
            RestoreCloakedSingleTabSourceIfAny(true);
            return;
        }

        const auto merge_hit = HitTestTopmostTabMergeTarget(source_window, cursor_screen_px);
        ClearAllExternalTabMergePreviews();

        TabBarController* src_tb = source_window->GetTabBar();
        if (src_tb == nullptr || tab_index >= src_tb->GetTabCount()) {
            (void)EndCustomSnapSession(cursor_screen_px, true);
            RestoreCloakedSingleTabSourceIfAny(false);
            return;
        }

        const bool is_single_tab_source = (src_tb->GetTabCount() == 1);

        // Branch 1: Dropped onto another FileExplorerWindow's TabBar -> Merge
        if (merge_hit.has_value() &&
            merge_hit->target_window != nullptr &&
            merge_hit->target_window->IsValid()) {
            (void)EndCustomSnapSession(cursor_screen_px, true);
            TabBarController* dst_tb = merge_hit->target_window->GetTabBar();
            if (dst_tb != nullptr) {
                if (is_single_tab_source) {
                    cloaked_single_tab_drag_source_ = nullptr;
                    if (ctx_.eventBus != nullptr) {
                        ctx_.eventBus->Publish(events::ApplyCustomWindowSnapEvent{
                            source_window->GetHwnd(),
                            {},
                            {},
                            true,
                            nullptr,
                        });
                    }
                    (void)source_window->SetCloaked(true);
                    source_window->Hide();
                }
                auto detached = src_tb->DetachTabByIndex(tab_index);
                if (detached.has_value()) {
                    (void)dst_tb->AdoptTransferredTabAt(
                        std::move(*detached),
                        merge_hit->insert_index,
                        true);
                    (void)merge_hit->target_window->ForceActivateWindow();
                }
                return;
            }
        }

        // Query Branch 2 (Top Snap / Top-Edge Maximize) vs Branch 3 (Move / Tear-Off Window)
        const events::CustomDragSnapOutcome snap_outcome =
            EndCustomSnapSession(cursor_screen_px, false);

        RectI pre_snap_restore_px{};
        if (is_single_tab_source && ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::ApplyCustomWindowSnapEvent{
                source_window->GetHwnd(),
                {},
                {},
                snap_outcome.action == events::CustomDragSnapAction::None,
                &pre_snap_restore_px,
            });
        }

        const RectI drop_normal_bounds = ComputeTearOffWindowBoundsPx(
            source_window,
            cursor_screen_px,
            anchor_ratio_x,
            anchor_ratio_y,
            pre_snap_restore_px);

        if (is_single_tab_source) {
            cloaked_single_tab_drag_source_ = nullptr;
            HWND src_hwnd = source_window->GetHwnd();

            if (snap_outcome.action == events::CustomDragSnapAction::SnapToZone ||
                snap_outcome.action == events::CustomDragSnapAction::MaximizeOnMonitor) {
                if (ctx_.eventBus != nullptr) {
                    ctx_.eventBus->Publish(events::ApplyCustomWindowSnapEvent{
                        src_hwnd,
                        snap_outcome,
                        drop_normal_bounds,
                        false,
                        nullptr,
                    });
                }
                (void)source_window->SetCloaked(false);
                (void)source_window->ForceActivateWindow();
                return;
            }

            // Ordinary drop: simply move (and unmaximize if needed) the single-tab window to drop point
            if (::IsZoomed(src_hwnd) != FALSE) {
                ::ShowWindow(src_hwnd, SW_SHOWNORMAL);
            }
            source_window->SetBounds(
                drop_normal_bounds,
                SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
            (void)source_window->SetCloaked(false);
            (void)source_window->ForceActivateWindow();
            return;
        }

        // Multi-tab source tear-off: detach tab and create new window (normal, snapped, or maximized)
        auto detached = src_tb->DetachTabByIndex(tab_index);
        if (!detached.has_value()) {
            return;
        }
        const std::wstring path = detached->current_path;

        if (snap_outcome.action == events::CustomDragSnapAction::MaximizeOnMonitor) {
            RectI max_mon_normal = drop_normal_bounds;
            if (!snap_outcome.workAreaRect.IsEmpty()) {
                const int32_t w = std::clamp(
                    drop_normal_bounds.Width(),
                    320,
                    (std::max)(320, snap_outcome.workAreaRect.Width()));
                const int32_t h = std::clamp(
                    drop_normal_bounds.Height(),
                    240,
                    (std::max)(240, snap_outcome.workAreaRect.Height()));
                const int32_t x = snap_outcome.workAreaRect.left +
                                  (snap_outcome.workAreaRect.Width() - w) / 2;
                const int32_t y = snap_outcome.workAreaRect.top +
                                  (snap_outcome.workAreaRect.Height() - h) / 2;
                max_mon_normal = RectI::FromXYWH(x, y, w, h);
            }
            FileExplorerWindow* new_wnd = CreateAndShowExplorerWindow(
                path,
                {},
                std::move(*detached),
                max_mon_normal,
                true);
            if (new_wnd != nullptr && new_wnd->IsValid() && ctx_.eventBus != nullptr) {
                ctx_.eventBus->Publish(events::ApplyCustomWindowSnapEvent{
                    new_wnd->GetHwnd(),
                    snap_outcome,
                    max_mon_normal,
                    false,
                    nullptr,
                });
            }
            return;
        }

        FileExplorerWindow* new_wnd = CreateAndShowExplorerWindow(
            path,
            {},
            std::move(*detached),
            drop_normal_bounds,
            false);
        if (snap_outcome.action == events::CustomDragSnapAction::SnapToZone &&
            new_wnd != nullptr &&
            new_wnd->IsValid() &&
            ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::ApplyCustomWindowSnapEvent{
                new_wnd->GetHwnd(),
                snap_outcome,
                drop_normal_bounds,
                false,
                nullptr,
            });
            (void)new_wnd->ForceActivateWindow();
        }
    }

    void CloseWindowBundle(FileExplorerWindow* target_win) {
        if (target_win == nullptr) {
            return;
        }
        if (cloaked_single_tab_drag_source_ == target_win) {
            cloaked_single_tab_drag_source_ = nullptr;
        }
        (void)EndCustomSnapSession(PointI{}, true);
        tab_drag_ghost_.Dismiss();
        ClearAllExternalTabMergePreviews();

        HMONITOR closing_monitor = nullptr;
        if (target_win->IsValid()) {
            closing_monitor = ::MonitorFromWindow(
                target_win->GetHwnd(),
                MONITOR_DEFAULTTONEAREST);
        }

        std::unique_ptr<ManagedExplorerWindowBundle> bundle_to_close;
        for (auto it = windows_.begin(); it != windows_.end(); ++it) {
            if (*it && (*it)->window.get() == target_win) {
                bundle_to_close = std::move(*it);
                windows_.erase(it);
                break;
            }
        }

        if (bundle_to_close) {
            if (bundle_to_close->window) {
                bundle_to_close->window->SetOnWindowClosed(nullptr);
            }
            // Shut down preview STA child HWND & async workers BEFORE destroying parent HWND!
            if (bundle_to_close->preview_pane) {
                bundle_to_close->preview_pane->Shutdown();
            }
            if (bundle_to_close->search_engine) {
                bundle_to_close->search_engine->SetOnSearchSnapshotReady(nullptr);
                bundle_to_close->search_engine->Shutdown();
            }
            if (bundle_to_close->window) {
                bundle_to_close->window->SetCustomViewCommandAdapter({});
                if (auto* addr_bar = bundle_to_close->window->GetAddressBar()) {
                    addr_bar->SetOnRecycleBinEmptyClicked(nullptr);
                    addr_bar->SetOnRecycleBinRestoreClicked(nullptr);
                }
            }
            if (bundle_to_close->recycle_bin_view) {
                bundle_to_close->recycle_bin_view->SetOnSelectionSummaryChanged(nullptr);
                bundle_to_close->recycle_bin_view->SetOnSortChanged(nullptr);
                bundle_to_close->recycle_bin_view->SetChromeVisibilityHooks(nullptr, nullptr, nullptr, nullptr);
                bundle_to_close->recycle_bin_view->Shutdown();
            }
            if (bundle_to_close->this_pc_view) {
                bundle_to_close->this_pc_view->SetOnNavigateDrive(nullptr);
                bundle_to_close->this_pc_view->SetOnSelectionSummaryChanged(nullptr);
                bundle_to_close->this_pc_view->SetOnPrepareDriveEject(nullptr);
                bundle_to_close->this_pc_view->SetChromeVisibilityHooks(nullptr, nullptr, nullptr, nullptr);
                bundle_to_close->this_pc_view->Shutdown();
            }
            if (bundle_to_close->window) {
                bundle_to_close->window->SetOnBlurBudgetStateChanged(nullptr);
                if (auto* viewport = bundle_to_close->window->GetFileListViewport()) {
                    viewport->SetOnBeforeFileMutation(nullptr);
                    viewport->SetChromeVisibilityHooks(nullptr, nullptr, nullptr, nullptr);
                }
                bundle_to_close->window->CloseAndDestroy();
            }

            if (closing_monitor != nullptr && ctx_.eventBus != nullptr) {
                bool other_maximized_on_monitor = false;
                for (const auto& remaining : windows_) {
                    if (remaining && remaining->window && remaining->window->IsValid()) {
                        const HWND rem_hwnd = remaining->window->GetHwnd();
                        if (::IsWindowVisible(rem_hwnd) && ::IsZoomed(rem_hwnd) &&
                            ::MonitorFromWindow(rem_hwnd, MONITOR_DEFAULTTONEAREST) == closing_monitor) {
                            other_maximized_on_monitor = true;
                            break;
                        }
                    }
                }
                if (!other_maximized_on_monitor) {
                    struct MonitorEnumCtx {
                        HMONITOR target_monitor = nullptr;
                        DWORD self_pid = 0;
                        bool found_maximized = false;
                    } enum_ctx{closing_monitor, ::GetCurrentProcessId(), false};

                    ::EnumWindows(
                        [](HWND hwnd, LPARAM lparam) -> BOOL {
                            auto* c = reinterpret_cast<MonitorEnumCtx*>(lparam);
                            if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd) || !::IsZoomed(hwnd)) {
                                return TRUE;
                            }
                            DWORD pid = 0;
                            ::GetWindowThreadProcessId(hwnd, &pid);
                            if (pid == c->self_pid) {
                                return TRUE;
                            }
                            const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
                            const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                            if ((style & WS_CHILD) != 0 ||
                                (ex_style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0) {
                                return TRUE;
                            }
                            DWORD cloaked = 0;
                            if (SUCCEEDED(::DwmGetWindowAttribute(
                                    hwnd,
                                    DWMWA_CLOAKED,
                                    &cloaked,
                                    sizeof(cloaked))) &&
                                cloaked != 0) {
                                return TRUE;
                            }
                            wchar_t cls_name[64]{};
                            if (::GetClassNameW(hwnd, cls_name, static_cast<int>(std::size(cls_name))) > 0) {
                                const std::wstring_view cls(cls_name);
                                if (cls == L"Progman" || cls == L"WorkerW" ||
                                    cls == L"Shell_TrayWnd" || cls == L"Shell_SecondaryTrayWnd") {
                                    return TRUE;
                                }
                            }
                            if (::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) ==
                                c->target_monitor) {
                                c->found_maximized = true;
                                return FALSE;
                            }
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&enum_ctx));
                    other_maximized_on_monitor = enum_ctx.found_maximized;
                }
                if (!other_maximized_on_monitor) {
                    ctx_.eventBus->Publish(events::MonitorOcclusionChangedEvent{
                        closing_monitor,
                        events::OcclusionState::Normal});
                }
            }

            if (windows_.empty() && ctx_.texturePool != nullptr) {
                ctx_.texturePool->TrimDynamicPool(0);
                ctx_.texturePool->TrimSharedTypePool(0);
            }

            // Defer C++ object deletion to next main-thread tick so HandleMessage(WM_CLOSE) unwinds safely
            if (ctx_.eventBus) {
                auto shared_holder = std::shared_ptr<ManagedExplorerWindowBundle>(
                    std::move(bundle_to_close));
                const ShellHostContext trim_ctx = ctx_;
                ctx_.eventBus->PostCallbackToMainThread([shared_holder, trim_ctx]() mutable {
                    shared_holder.reset();
                    if (file_manager::FileExplorerWindow::GetOpenWindowCount() <= 0 &&
                        trim_ctx.renderEngine != nullptr &&
                        trim_ctx.renderEngine->IsInitialized()) {
                        if (trim_ctx.texturePool != nullptr) {
                            trim_ctx.texturePool->TrimDynamicPool(0);
                            trim_ctx.texturePool->TrimSharedTypePool(0);
                        }
                        if (trim_ctx.brushFontCache != nullptr) {
                            trim_ctx.brushFontCache->TrimTransientCaches();
                        }
                        trim_ctx.renderEngine->TrimDxgiDevice();
                        if (trim_ctx.eventBus != nullptr) {
                            trim_ctx.eventBus->Publish(events::RequestIdleMemoryTrimEvent{});
                        }
                    }
                });
            }
        }
        if (!windows_.empty()) {
            ScheduleBlurBudgetReconcile(16u);
        }
        state_store_.FlushNow();
    }

    // ========================================================================
    // Event-Driven Z-Order Occlusion Culling & GDI Snapshot Freeze
    // - Daily multi-window use (<= 6 visible folders): completely bypassed (O(1) no-op).
    // - Heavy pileup (> 6 visible folders): keep top K = 3 visible non-occluded folders
    //   live (DComp + Blur/Theme), and freeze deep/occluded folders to static GDI snapshots
    //   (Opaque + SuspendSurfaceResources), preserving 180Hz dragging & cutting VRAM ~85%.
    // ========================================================================

    inline static constexpr wchar_t kBlurReconcileTimerWndClass[] =
        L"LiteShell_FileMgrBlurReconcileTimerWnd";
    inline static constexpr UINT_PTR kTimerIdBlurBudgetReconcile = 0x464D4252u; // 'FMBR'
    inline static constexpr UINT kBlurBudgetDebounceMs = 60u;
    inline static constexpr size_t kOcclusionCullingTriggerCount = 6u;
    inline static constexpr size_t kMaxLiveBlurExplorerWindows = 3u;
    inline static constexpr float kSuppressVisibleRatioThreshold = 0.15f;
    inline static constexpr float kRestoreVisibleRatioThreshold = 0.22f;
    inline static constexpr int kOcclusionGridDim = 8;

    static LRESULT CALLBACK BlurReconcileTimerWndProc(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            if (cs != nullptr) {
                ::SetWindowLongPtrW(
                    hwnd,
                    GWLP_USERDATA,
                    reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            }
            return TRUE;
        }
        auto* self = reinterpret_cast<FileManagerModule*>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_TIMER && wparam == kTimerIdBlurBudgetReconcile) {
            ::KillTimer(hwnd, kTimerIdBlurBudgetReconcile);
            if (self != nullptr) {
                self->blur_reconcile_timer_armed_ = false;
                self->ReconcileExplorerBlurBudget();
            }
            return 0;
        }
        return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    bool EnsureBlurReconcileTimerWindow() noexcept {
        if (blur_reconcile_hwnd_ != nullptr && ::IsWindow(blur_reconcile_hwnd_)) {
            return true;
        }
        const HINSTANCE hinst = ::GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        if (!::GetClassInfoExW(hinst, kBlurReconcileTimerWndClass, &wc)) {
            wc.lpfnWndProc = &FileManagerModule::BlurReconcileTimerWndProc;
            wc.hInstance = hinst;
            wc.lpszClassName = kBlurReconcileTimerWndClass;
            (void)::RegisterClassExW(&wc);
        }
        blur_reconcile_hwnd_ = ::CreateWindowExW(
            0,
            kBlurReconcileTimerWndClass,
            L"",
            0,
            0,
            0,
            0,
            0,
            HWND_MESSAGE,
            nullptr,
            hinst,
            this);
        return blur_reconcile_hwnd_ != nullptr;
    }

    void DestroyBlurReconcileTimerWindow() noexcept {
        if (blur_reconcile_hwnd_ != nullptr) {
            if (::IsWindow(blur_reconcile_hwnd_)) {
                if (blur_reconcile_timer_armed_) {
                    ::KillTimer(blur_reconcile_hwnd_, kTimerIdBlurBudgetReconcile);
                }
                ::DestroyWindow(blur_reconcile_hwnd_);
            }
            blur_reconcile_hwnd_ = nullptr;
        }
        blur_reconcile_timer_armed_ = false;
    }

    [[nodiscard]] bool HasAnyBlurSuppressedWindow() const noexcept {
        for (const auto& bundle : windows_) {
            if (bundle && bundle->window && bundle->window->IsBlurSuppressedByOcclusion()) {
                return true;
            }
        }
        return false;
    }

    void ScheduleBlurBudgetReconcile(UINT delay_ms = kBlurBudgetDebounceMs) noexcept {
        if (!initialized_ || windows_.empty()) {
            return;
        }
        if (windows_.size() <= kOcclusionCullingTriggerCount && !HasAnyBlurSuppressedWindow()) {
            return;
        }
        if (blur_reconcile_timer_armed_ && delay_ms >= kBlurBudgetDebounceMs) {
            return;
        }
        if (!EnsureBlurReconcileTimerWindow()) {
            return;
        }
        if (::SetTimer(blur_reconcile_hwnd_, kTimerIdBlurBudgetReconcile, delay_ms, nullptr) != 0) {
            blur_reconcile_timer_armed_ = true;
        }
    }

    void OnShellWindowEventForBlurBudget(const os::ShellWindowEvent& ev) noexcept {
        if (!initialized_ ||
            (windows_.size() <= kOcclusionCullingTriggerCount && !HasAnyBlurSuppressedWindow())) {
            return;
        }
        switch (ev.type) {
            case os::ShellWindowEventType::WindowMoveSizeStart:
                external_move_size_hwnd_ = ev.hwnd;
                return;
            case os::ShellWindowEventType::WindowMoveSizeEnd:
                if (external_move_size_hwnd_ == ev.hwnd || external_move_size_hwnd_ == nullptr) {
                    external_move_size_hwnd_ = nullptr;
                }
                ScheduleBlurBudgetReconcile(kBlurBudgetDebounceMs);
                return;
            case os::ShellWindowEventType::WindowDestroyed:
                if (external_move_size_hwnd_ == ev.hwnd) {
                    external_move_size_hwnd_ = nullptr;
                }
                ScheduleBlurBudgetReconcile(kBlurBudgetDebounceMs);
                return;
            case os::ShellWindowEventType::WindowActivated:
                if (external_move_size_hwnd_ != nullptr && !::IsWindow(external_move_size_hwnd_)) {
                    external_move_size_hwnd_ = nullptr;
                }
                ScheduleBlurBudgetReconcile(kBlurBudgetDebounceMs);
                return;
            case os::ShellWindowEventType::WindowShown:
            case os::ShellWindowEventType::WindowHidden:
            case os::ShellWindowEventType::WindowCloaked:
            case os::ShellWindowEventType::WindowUncloaked:
            case os::ShellWindowEventType::WindowMinimizeStart:
            case os::ShellWindowEventType::WindowMinimizeEnd:
            case os::ShellWindowEventType::WindowLocationChanged:
                if (external_move_size_hwnd_ == nullptr) {
                    ScheduleBlurBudgetReconcile(kBlurBudgetDebounceMs);
                }
                return;
            default:
                return;
        }
    }

    [[nodiscard]] static bool QueryEffectiveWindowRect(HWND hwnd, RECT& out_rc) noexcept {
        out_rc = RECT{};
        if (FAILED(::DwmGetWindowAttribute(
                hwnd,
                DWMWA_EXTENDED_FRAME_BOUNDS,
                &out_rc,
                sizeof(out_rc))) ||
            out_rc.right <= out_rc.left || out_rc.bottom <= out_rc.top) {
            if (!::GetWindowRect(hwnd, &out_rc)) {
                return false;
            }
        }
        return out_rc.right > out_rc.left && out_rc.bottom > out_rc.top;
    }

    [[nodiscard]] static bool IsOpaqueWindowOccluder(
        HWND hwnd,
        DWORD self_pid) noexcept {
        if (hwnd == nullptr || !::IsWindowVisible(hwnd) || ::IsIconic(hwnd) ||
            os::ShellHooks::IsWindowCloaked(hwnd)) {
            return false;
        }
        const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
        const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((style & WS_CHILD) != 0 || (ex_style & WS_EX_TRANSPARENT) != 0) {
            return false;
        }
        if ((ex_style & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (!::GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags)) {
                // UpdateLayeredWindow per-pixel alpha surface (shadows/OSD/widgets)
                return false;
            }
            if ((flags & LWA_COLORKEY) != 0 || ((flags & LWA_ALPHA) != 0 && alpha < 245)) {
                return false;
            }
        }

        wchar_t cls_buf[96]{};
        const int cls_len = ::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
        const std::wstring_view cls =
            (cls_len > 0) ? std::wstring_view(cls_buf, static_cast<size_t>(cls_len)) : std::wstring_view{};

        if (cls == L"Progman" || cls == L"WorkerW" ||
            cls == L"Shell_TrayWnd" || cls == L"Shell_SecondaryTrayWnd" ||
            cls == L"LiteShell_DesktopHostWnd") {
            return false;
        }

        DWORD pid = 0;
        ::GetWindowThreadProcessId(hwnd, &pid);
        if (pid == self_pid) {
            // Own-process shell overlays (WorkspaceOverview, StartMenu, QuickSettings, Calendar,
            // Launcher, OSD, TabDragGhost, PopupMenu) are transient; WorkspaceOverview is already
            // an opaque fullscreen surface so DWM culls behind it without freezing/unfreezing folders.
            return false;
        }

        if ((ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) {
            return false;
        }
        return true;
    }

    void ReconcileExplorerBlurBudget() {
        if (!initialized_ || windows_.empty()) {
            return;
        }

        if (windows_.size() <= kOcclusionCullingTriggerCount) {
            for (auto& bundle : windows_) {
                if (bundle && bundle->window && bundle->window->IsBlurSuppressedByOcclusion()) {
                    (void)bundle->window->SetBlurSuppressedByOcclusion(false);
                }
            }
            return;
        }

        if (external_move_size_hwnd_ != nullptr) {
            if (::IsWindow(external_move_size_hwnd_)) {
                ScheduleBlurBudgetReconcile(100u);
                return;
            }
            external_move_size_hwnd_ = nullptr;
        }
        for (const auto& bundle : windows_) {
            if (bundle && bundle->window && bundle->window->IsInSizeMoveLoop()) {
                ScheduleBlurBudgetReconcile(100u);
                return;
            }
        }

        std::unordered_map<HWND, FileExplorerWindow*> managed_by_hwnd;
        managed_by_hwnd.reserve(windows_.size());
        std::vector<FileExplorerWindow*> offscreen_windows;
        for (auto& bundle : windows_) {
            if (!bundle || !bundle->window || !bundle->window->IsValid()) {
                continue;
            }
            HWND hwnd = bundle->window->GetHwnd();
            if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd) ||
                os::ShellHooks::IsWindowCloaked(hwnd)) {
                offscreen_windows.push_back(bundle->window.get());
                continue;
            }
            managed_by_hwnd.emplace(hwnd, bundle->window.get());
        }
        if (managed_by_hwnd.size() <= kOcclusionCullingTriggerCount) {
            for (const auto& [hwnd, explorer] : managed_by_hwnd) {
                (void)hwnd;
                if (explorer != nullptr && explorer->IsBlurSuppressedByOcclusion()) {
                    (void)explorer->SetBlurSuppressedByOcclusion(false);
                }
            }
            return;
        }

        bool any_newly_suspended = false;
        for (FileExplorerWindow* explorer : offscreen_windows) {
            if (explorer != nullptr && explorer->SetBlurSuppressedByOcclusion(true, false)) {
                any_newly_suspended = true;
            }
        }

        struct ReconcileEnumCtx {
            const std::unordered_map<HWND, FileExplorerWindow*>* managed = nullptr;
            DWORD self_pid = 0;
            std::vector<RECT> occluders;
            std::vector<RECT> intersecting;
            size_t active_blur_count = 0;
            size_t matched_count = 0;
            bool any_newly_suspended = false;
        } enum_ctx{};
        enum_ctx.managed = &managed_by_hwnd;
        enum_ctx.self_pid = ::GetCurrentProcessId();
        enum_ctx.occluders.reserve(32);
        enum_ctx.intersecting.reserve(16);

        ::EnumWindows(
            [](HWND hwnd, LPARAM lparam) -> BOOL {
                auto* ctx = reinterpret_cast<ReconcileEnumCtx*>(lparam);
                auto it = ctx->managed->find(hwnd);
                if (it != ctx->managed->end()) {
                    FileExplorerWindow* explorer = it->second;
                    ++ctx->matched_count;

                    RECT exp_rc{};
                    if (!QueryEffectiveWindowRect(hwnd, exp_rc)) {
                        if (explorer->SetBlurSuppressedByOcclusion(true, false)) {
                            ctx->any_newly_suspended = true;
                        }
                        return (ctx->matched_count < ctx->managed->size()) ? TRUE : FALSE;
                    }

                    bool should_suppress = false;
                    if (ctx->active_blur_count >= kMaxLiveBlurExplorerWindows) {
                        should_suppress = true;
                    } else if (!ctx->occluders.empty()) {
                        ctx->intersecting.clear();
                        for (const RECT& occ : ctx->occluders) {
                            if (occ.left <= exp_rc.left && occ.top <= exp_rc.top &&
                                occ.right >= exp_rc.right && occ.bottom >= exp_rc.bottom) {
                                should_suppress = true;
                                break;
                            }
                            if (occ.right > exp_rc.left && occ.left < exp_rc.right &&
                                occ.bottom > exp_rc.top && occ.top < exp_rc.bottom) {
                                ctx->intersecting.push_back(occ);
                            }
                        }

                        if (!should_suppress && !ctx->intersecting.empty()) {
                            const int w = exp_rc.right - exp_rc.left;
                            const int h = exp_rc.bottom - exp_rc.top;
                            int visible_pts = 0;
                            constexpr int kTotalPts = kOcclusionGridDim * kOcclusionGridDim;
                            for (int gy = 0; gy < kOcclusionGridDim; ++gy) {
                                const LONG py = exp_rc.top +
                                    static_cast<LONG>(((2 * gy + 1) * static_cast<int64_t>(h)) /
                                                      (2 * kOcclusionGridDim));
                                for (int gx = 0; gx < kOcclusionGridDim; ++gx) {
                                    const LONG px = exp_rc.left +
                                        static_cast<LONG>(((2 * gx + 1) * static_cast<int64_t>(w)) /
                                                          (2 * kOcclusionGridDim));
                                    bool covered = false;
                                    for (const RECT& occ : ctx->intersecting) {
                                        if (px >= occ.left && px < occ.right &&
                                            py >= occ.top && py < occ.bottom) {
                                            covered = true;
                                            break;
                                        }
                                    }
                                    if (!covered) {
                                        ++visible_pts;
                                    }
                                }
                            }
                            const float visible_ratio =
                                static_cast<float>(visible_pts) / static_cast<float>(kTotalPts);
                            const float threshold = explorer->IsBlurSuppressedByOcclusion()
                                ? kRestoreVisibleRatioThreshold
                                : kSuppressVisibleRatioThreshold;
                            should_suppress = (visible_ratio < threshold);
                        }
                    }

                    if (explorer->SetBlurSuppressedByOcclusion(should_suppress, false)) {
                        ctx->any_newly_suspended = true;
                    }
                    if (!should_suppress) {
                        ++ctx->active_blur_count;
                    }
                    // Upper FileExplorerWindows also occlude lower FileExplorerWindows in Z-order.
                    ctx->occluders.push_back(exp_rc);
                    return (ctx->matched_count < ctx->managed->size()) ? TRUE : FALSE;
                }

                if (IsOpaqueWindowOccluder(hwnd, ctx->self_pid)) {
                    RECT occ_rc{};
                    if (QueryEffectiveWindowRect(hwnd, occ_rc) &&
                        (occ_rc.right - occ_rc.left) >= 64 &&
                        (occ_rc.bottom - occ_rc.top) >= 64) {
                        ctx->occluders.push_back(occ_rc);
                    }
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&enum_ctx));

        if ((any_newly_suspended || enum_ctx.any_newly_suspended) &&
            ctx_.renderEngine != nullptr && ctx_.renderEngine->IsInitialized()) {
            ctx_.renderEngine->TrimDxgiDevice();
        }
    }

    ShellHostContext ctx_{};
    bool initialized_ = false;
    bool verbs_registered_ = false;

    FileManagerStateStore state_store_;
    shell_view::OleDragDropEngine drag_drop_engine_;
    TabDragGhostWindow tab_drag_ghost_;
    FileExplorerWindow* cloaked_single_tab_drag_source_ = nullptr;
    bool custom_snap_session_active_ = false;
    HWND external_move_size_hwnd_ = nullptr;
    bool blur_reconcile_timer_armed_ = false;
    HWND blur_reconcile_hwnd_ = nullptr;
    os::ShellHooks::ObserverId shell_hooks_observer_id_ = 0;
    std::vector<std::unique_ptr<ManagedExplorerWindowBundle>> windows_;

    DWORD shell_windows_cookie_ = 0;
    HWND shell_windows_dummy_hwnd_ = nullptr;

    core::EventBus::ScopedSubscription nav_select_sub_;
    core::EventBus::ScopedSubscription theme_sub_;
    core::EventBus::ScopedSubscription workspace_sub_;
    core::EventBus::ScopedSubscription occlusion_sub_;
    core::EventBus::ScopedSubscription display_topology_sub_;
    core::EventBus::ScopedSubscription device_lost_sub_;
    core::EventBus::ScopedSubscription view_options_sub_;
};

} // namespace

std::unique_ptr<IShellModule> CreateFileManagerModule() {
    return std::make_unique<FileManagerModule>();
}

} // namespace liteshell::modules
