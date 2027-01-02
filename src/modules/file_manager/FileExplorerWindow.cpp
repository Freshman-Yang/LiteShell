#include "os/pch.h"
#include "modules/file_manager/FileExplorerWindow.h"
#include "os/system/DriveStorageUtils.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "modules/file_manager/ThisPcDrivesView.h"
#include "modules/file_manager/RecycleBinView.h"
#include "modules/file_manager/ZipArchiveReader.h"
#include "common/Constants.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/ShellHooks.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/PortableDeviceManager.h"
#include "ui/controls/PopupMenuWindow.h"
#include <cwctype>
#include <dbt.h>
#include <dwmapi.h>
#include <filesystem>
#include <propsys.h>
#include <propkey.h>
#include <uxtheme.h>
#include <windowsx.h>
#include <winnetwk.h>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "mpr.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "uxtheme.lib")

namespace liteshell::modules::file_manager {

namespace {

constexpr UINT_PTR kTimerIdStateFlushDebounce = 0x5102;
constexpr UINT_PTR kTimerIdNavTransitionFallback = 0x5103;
constexpr UINT kStateDebounceTimerMs = 520;
constexpr UINT kNavTransitionFallbackMs = 45;
constexpr float kAutoCollapsePreviewWindowWidthDip = 640.0f;

[[nodiscard]] bool IsDriveRootPathLocal(std::wstring_view raw_path, wchar_t* out_letter = nullptr) noexcept {
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(raw_path);
    if ((stripped.size() == 2 && std::iswalpha(stripped[0]) && stripped[1] == L':') ||
        (stripped.size() == 3 && std::iswalpha(stripped[0]) && stripped[1] == L':' &&
         (stripped[2] == L'\\' || stripped[2] == L'/'))) {
        if (out_letter != nullptr) {
            *out_letter = static_cast<wchar_t>(::towupper(stripped[0]));
        }
        return true;
    }
    return false;
}

[[nodiscard]] bool NormalizedFolderPathsEqual(std::wstring_view a, std::wstring_view b) {
    return HashNormalizedPathFnv1a64(DirectoryEnumerator::NormalizeDirectoryPath(a)) ==
           HashNormalizedPathFnv1a64(DirectoryEnumerator::NormalizeDirectoryPath(b));
}

[[nodiscard]] bool SnapshotContainsAllTargetPaths(
    const DirectorySnapshot& snap,
    std::span<const std::wstring> targets) noexcept {
    if (targets.empty()) {
        return true;
    }
    const size_t count = snap.GetVisibleCount();
    for (const auto& t : targets) {
        if (t.empty()) {
            continue;
        }
        const uint64_t h = HashNormalizedPathFnv1a64(t);
        bool found = false;
        for (size_t i = 0; i < count; ++i) {
            if (snap.GetSortedEntry(i).id_hash == h) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool HasNonWhitespace(std::wstring_view sv) noexcept {
    for (wchar_t ch : sv) {
        if (std::iswspace(static_cast<wint_t>(ch)) == 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsThisPcVirtualPath(std::wstring_view path) noexcept {
    return path == shell_view::kVirtualPathThisPc ||
           path == shell_view::kClsidThisPc ||
           path == L"shell:ThisPCDesktopFolder" ||
           path == L"此电脑" ||
           path == L"本機" ||
           path == L"此電腦" ||
           path == L"This PC";
}

[[nodiscard]] bool IsRecycleBinVirtualPath(std::wstring_view path) noexcept {
    return path == shell_view::kVirtualPathRecycleBin ||
           path == shell_view::kClsidRecycleBin ||
           path == L"回收站" ||
           path == L"資源回收筒" ||
           path == L"Recycle Bin";
}

[[nodiscard]] bool IsSpecialVirtualViewPath(std::wstring_view path) noexcept {
    return IsThisPcVirtualPath(path) || IsRecycleBinVirtualPath(path);
}

void StampWindowAumid(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    Microsoft::WRL::ComPtr<IPropertyStore> store;
    if (SUCCEEDED(::SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store))) && store != nullptr) {
        PROPVARIANT pv{};
        pv.vt = VT_LPWSTR;
        pv.pwszVal = const_cast<PWSTR>(kFileManagerAumid);
        (void)store->SetValue(PKEY_AppUserModel_ID, pv);
        (void)store->Commit();
    }

    static HICON s_big_icon = nullptr;
    static HICON s_small_icon = nullptr;
    static std::once_flag s_icon_once;
    std::call_once(s_icon_once, []() {
        wchar_t win_dir[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
        const std::wstring explorer_exe = (len > 0 && len < MAX_PATH)
                                              ? (std::wstring(win_dir) + L"\\explorer.exe")
                                              : L"C:\\Windows\\explorer.exe";
        ::ExtractIconExW(explorer_exe.c_str(), 0, &s_big_icon, &s_small_icon, 1);
    });
    if (s_big_icon != nullptr) {
        ::SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(s_big_icon));
    }
    if (s_small_icon != nullptr) {
        ::SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(s_small_icon));
    }
}

} // namespace

// ============================================================================
// ExplorerRootWidget: Root Container Handling 6 DIP Splitters & Status Bar
// ============================================================================

class FileExplorerWindow::ExplorerRootWidget : public ui::Widget {
public:
    explicit ExplorerRootWidget(FileExplorerWindow* owner) : owner_(owner) {
        SetId("filemgr.root");
    }

    [[nodiscard]] ui::Widget* HitTest(PointF window_pos_dip) override {
        if (!IsVisible() || GetOpacity() <= 0.0f) {
            return nullptr;
        }
        const PointF local_pt = WindowToLocal(window_pos_dip);
        if (owner_ != nullptr && ContainsLocalPoint(local_pt)) {
            const bool popup_open =
                owner_->address_bar_ &&
                (owner_->address_bar_->IsSubfolderPopupOpen() ||
                 owner_->address_bar_->IsAutocompletePopupOpen());
            if (!popup_open) {
                if (owner_->left_splitter_rect_dip_.Contains(local_pt) ||
                    (owner_->IsPreviewEffectivelyVisible() &&
                     owner_->right_splitter_rect_dip_.Contains(local_pt))) {
                    return this;
                }
            }
        }
        return Widget::HitTest(window_pos_dip);
    }

    [[nodiscard]] ui::CursorType GetCursorAt(PointF local_pos_dip) const noexcept override {
        if (owner_ != nullptr) {
            if (owner_->active_splitter_drag_ != ActiveSplitterDrag::None) {
                return ui::CursorType::SizeWE;
            }
            const bool popup_open =
                owner_->address_bar_ &&
                (owner_->address_bar_->IsSubfolderPopupOpen() ||
                 owner_->address_bar_->IsAutocompletePopupOpen());
            if (!popup_open &&
                (owner_->left_splitter_rect_dip_.Contains(local_pos_dip) ||
                 (owner_->IsPreviewEffectivelyVisible() &&
                  owner_->right_splitter_rect_dip_.Contains(local_pos_dip)))) {
                return ui::CursorType::SizeWE;
            }
        }
        return ui::CursorType::Arrow;
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        // Paint root surface:
        // - In "blur" style: full-window frosted-glass shell tint across TabBar & NavSidebar,
        //   while Toolbar Deck (Active Tab + Address + Command), Workspace Canvas, Preview Pane,
        //   and Bottom Status Bar layer cleanly via ExplorerSurfacePalette.
        // - In "win11" style (or solid fallback): crisp Fluent 2 layered opaque tones.
        ColorRgba root_tint = ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
        bool glass_active = (root_tint.a < 0.95f);
        if (owner_->host_ctx_.themeManager != nullptr) {
            const auto theme = owner_->host_ctx_.themeManager->GetResolvedTheme();
            glass_active = core::ThemeManager::IsGlassStyleActive(theme, owner_->backdrop_active_);
            root_tint = core::ThemeManager::ResolveWindowSurfaceTint(
                theme, core::ShellSurfaceKind::FileManager, owner_->backdrop_active_, false);
        }
        const ExplorerSurfacePalette surf_pal =
            ExplorerSurfacePalette::Resolve(ctx.brushes, /*glass_override_valid=*/true, glass_active);
        {
            const RectF local = GetLocalBounds();
            if (!local.IsEmpty()) {
                if (glass_active) {
                    if (auto* root_br = ctx.brushes->GetOrCreateSolidBrush(root_tint)) {
                        ctx.dc->FillRectangle(
                            D2D1::RectF(local.left, local.top, local.right, local.bottom),
                            root_br);
                    }
                } else {
                    const float tab_bottom =
                        (owner_->tab_bar_ && !owner_->tab_bar_->GetBounds().IsEmpty())
                            ? std::clamp(owner_->tab_bar_->GetBounds().bottom, 0.0f, local.bottom)
                            : (std::min)(42.0f, local.bottom);
                    if (tab_bottom > local.top) {
                        if (auto* tab_br = ctx.brushes->GetOrCreateSolidBrush(root_tint)) {
                            ctx.dc->FillRectangle(
                                D2D1::RectF(local.left, local.top, local.right, tab_bottom),
                                tab_br);
                        }
                    }
                    if (local.bottom > tab_bottom) {
                        if (auto* body_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.content_canvas)) {
                            ctx.dc->FillRectangle(
                                D2D1::RectF(local.left, tab_bottom, local.right, local.bottom),
                                body_br);
                        }
                    }
                }
            }
        }

        // Paint right preview pane placeholder if open and no Part B preview widget is attached yet
        if (owner_->IsPreviewEffectivelyVisible() &&
            (!owner_->preview_pane_widget_ || !owner_->preview_pane_widget_->IsVisible())) {
            const RectF& prc = owner_->preview_zone_rect_dip_;
            if (!prc.IsEmpty() &&
                (ctx.clip_rect_dip.IsEmpty() || prc.Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip))) {
                if (auto* surf = ctx.brushes->GetOrCreateSolidBrush(surf_pal.preview_canvas)) {
                    ctx.dc->FillRectangle(
                        D2D1::RectF(prc.left, prc.top, prc.right, prc.bottom),
                        surf);
                }
                if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
                    ctx.dc->DrawLine(
                        D2D1::Point2F(prc.left, prc.top),
                        D2D1::Point2F(prc.left, prc.bottom),
                        border,
                        1.0f);
                }
                const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                const std::wstring hint = is_en ? L"Select a file to preview" : ZhUiC(L"选择一个文件以预览");
                auto* center_caption_fmt = ctx.brushes->GetOrCreateTextFormat(
                    L"Segoe UI Variable Text",
                    12.0f,
                    DWRITE_FONT_WEIGHT_NORMAL,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_TEXT_ALIGNMENT_CENTER,
                    DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                    DWRITE_WORD_WRAPPING_NO_WRAP);
                auto layout = ctx.brushes->GetOrCreateTextLayout(
                    hint,
                    center_caption_fmt,
                    (std::max)(40.0f, prc.Width() - 24.0f),
                    32.0f,
                    true);
                if (layout) {
                    if (auto* sec = ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(prc.left + 12.0f, prc.Center().y - 16.0f),
                            layout.Get(),
                            sec);
                    }
                }
            }
        }

        // Paint Bottom Status Bar (anchored footer across both "blur" and "win11" styles)
        const RectF& sb_rc = owner_->status_bar_rect_dip_;
        if (!sb_rc.IsEmpty() &&
            (ctx.clip_rect_dip.IsEmpty() || sb_rc.Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip))) {
            if (surf_pal.status_bar.a > 0.001f) {
                if (auto* surf = ctx.brushes->GetOrCreateSolidBrush(surf_pal.status_bar)) {
                    ctx.dc->FillRectangle(
                        D2D1::RectF(sb_rc.left, sb_rc.top, sb_rc.right, sb_rc.bottom),
                        surf);
                }
            }
            if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(sb_rc.left, sb_rc.top),
                    D2D1::Point2F(sb_rc.right, sb_rc.top),
                    border,
                    1.0f);
            }
            if (!owner_->status_bar_left_text_.empty()) {
                const float max_w = (std::max)(0.0f, sb_rc.Width() - 128.0f);
                if (max_w > 16.0f) {
                    auto layout = ctx.brushes->GetOrCreateTextLayout(
                        owner_->status_bar_left_text_,
                        TextFormatRole::Caption,
                        max_w,
                        sb_rc.Height(),
                        true);
                    if (layout) {
                        if (auto* sec = ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(sb_rc.left + 12.0f, sb_rc.top),
                                layout.Get(),
                                sec);
                        }
                    }
                }
            }
            // Subtle divider between View Mode buttons and Preview Pane toggle button on Status Bar right
            if (owner_->btn_status_preview_pane_ && owner_->btn_status_preview_pane_->IsVisible() &&
                owner_->btn_status_grid_view_ && owner_->btn_status_grid_view_->IsVisible()) {
                const RectF grc = owner_->btn_status_grid_view_->GetBounds();
                const RectF prc = owner_->btn_status_preview_pane_->GetBounds();
                if (!grc.IsEmpty() && !prc.IsEmpty()) {
                    const float div_x = (grc.right + prc.left) * 0.5f;
                    const float div_top = sb_rc.top + (sb_rc.Height() - 14.0f) * 0.5f;
                    if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
                        ctx.dc->DrawLine(
                            D2D1::Point2F(div_x, div_top),
                            D2D1::Point2F(div_x, div_top + 14.0f),
                            border,
                            1.0f);
                    }
                }
            }
        }
    }

    void OnPaintOverlay(const ui::PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }
        // Highlight hovered or active resize splitter cleanly on top of child edges
        const ActiveSplitterDrag sp_kind =
            (owner_->active_splitter_drag_ != ActiveSplitterDrag::None)
                ? owner_->active_splitter_drag_
                : hovered_splitter_;
        if (sp_kind != ActiveSplitterDrag::None) {
            const RectF& sp_rc = (sp_kind == ActiveSplitterDrag::LeftNavSplitter)
                ? owner_->left_splitter_rect_dip_
                : owner_->right_splitter_rect_dip_;
            if (!sp_rc.IsEmpty() &&
                (ctx.clip_rect_dip.IsEmpty() || sp_rc.Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip))) {
                ColorRgba col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                if (owner_->active_splitter_drag_ == ActiveSplitterDrag::None) {
                    col.a *= 0.55f;
                }
                if (auto* br = ctx.brushes->GetOrCreateSolidBrush(col)) {
                    ctx.dc->FillRectangle(
                        D2D1::RectF(sp_rc.Center().x - 1.0f, sp_rc.top, sp_rc.Center().x + 1.0f, sp_rc.bottom),
                        br);
                }
            }
        }
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (owner_ == nullptr || event.button != ui::MouseButton::Left) {
            return;
        }
        const PointF pt = event.local_pos_dip;
        if (owner_->left_splitter_rect_dip_.Contains(pt)) {
            owner_->active_splitter_drag_ = ActiveSplitterDrag::LeftNavSplitter;
            owner_->splitter_drag_start_x_dip_ = pt.x;
            owner_->splitter_drag_start_width_dip_ = owner_->nav_sidebar_width_dip_;
            CaptureMouse();
            InvalidateSplitterRect(ActiveSplitterDrag::LeftNavSplitter);
            event.handled = true;
            return;
        }
        if (owner_->IsPreviewEffectivelyVisible() && owner_->right_splitter_rect_dip_.Contains(pt)) {
            owner_->active_splitter_drag_ = ActiveSplitterDrag::RightPreviewSplitter;
            owner_->splitter_drag_start_x_dip_ = pt.x;
            owner_->splitter_drag_start_width_dip_ = owner_->preview_pane_width_dip_;
            CaptureMouse();
            InvalidateSplitterRect(ActiveSplitterDrag::RightPreviewSplitter);
            event.handled = true;
        }
    }

    void OnMouseMove(ui::MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        if (owner_->active_splitter_drag_ == ActiveSplitterDrag::None) {
            ActiveSplitterDrag next_hov = ActiveSplitterDrag::None;
            if (owner_->left_splitter_rect_dip_.Contains(event.local_pos_dip)) {
                next_hov = ActiveSplitterDrag::LeftNavSplitter;
            } else if (owner_->IsPreviewEffectivelyVisible() &&
                       owner_->right_splitter_rect_dip_.Contains(event.local_pos_dip)) {
                next_hov = ActiveSplitterDrag::RightPreviewSplitter;
            }
            if (next_hov != hovered_splitter_) {
                const ActiveSplitterDrag prev_hov = hovered_splitter_;
                hovered_splitter_ = next_hov;
                InvalidateSplitterRect(prev_hov);
                InvalidateSplitterRect(next_hov);
            }
            return;
        }
        const float dx = event.local_pos_dip.x - owner_->splitter_drag_start_x_dip_;
        if (owner_->active_splitter_drag_ == ActiveSplitterDrag::LeftNavSplitter) {
            owner_->nav_sidebar_width_dip_ = std::clamp(
                owner_->splitter_drag_start_width_dip_ + dx,
                FileManagerLayoutState::kMinNavSidebarWidthDip,
                FileManagerLayoutState::kMaxNavSidebarWidthDip);
            if (owner_->state_store_ != nullptr) {
                owner_->state_store_->SetNavSidebarWidthDip(owner_->nav_sidebar_width_dip_);
            }
        } else if (owner_->active_splitter_drag_ == ActiveSplitterDrag::RightPreviewSplitter) {
            owner_->preview_pane_width_dip_ = std::clamp(
                owner_->splitter_drag_start_width_dip_ - dx,
                FileManagerLayoutState::kMinPreviewPaneWidthDip,
                FileManagerLayoutState::kMaxPreviewPaneWidthDip);
            if (owner_->state_store_ != nullptr) {
                owner_->state_store_->SetPreviewPaneWidthDip(owner_->preview_pane_width_dip_);
            }
        }
        owner_->ArrangeFiveZones();
        owner_->widget_host_.InvalidateAll();
        event.handled = true;
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (owner_ != nullptr &&
            owner_->active_splitter_drag_ != ActiveSplitterDrag::None &&
            event.button == ui::MouseButton::Left) {
            const ActiveSplitterDrag ended_drag = owner_->active_splitter_drag_;
            owner_->active_splitter_drag_ = ActiveSplitterDrag::None;
            ReleaseMouseCapture();
            InvalidateSplitterRect(ended_drag);
            event.handled = true;
        }
    }

    void OnMouseDoubleClick(ui::MouseEvent& event) override {
        if (owner_ == nullptr || event.button != ui::MouseButton::Left) {
            return;
        }
        const PointF pt = event.local_pos_dip;
        // Double-click left splitter -> reset to 220 DIP;
        // Double-click right splitter -> reset to 300 DIP.
        if (owner_->left_splitter_rect_dip_.Contains(pt)) {
            owner_->nav_sidebar_width_dip_ = FileManagerLayoutState::kDefaultNavSidebarWidthDip;
            if (owner_->state_store_ != nullptr) {
                owner_->state_store_->SetNavSidebarWidthDip(owner_->nav_sidebar_width_dip_);
            }
            owner_->ArrangeFiveZones();
            owner_->widget_host_.InvalidateAll();
            event.handled = true;
            return;
        }
        if (owner_->preview_pane_open_ && owner_->right_splitter_rect_dip_.Contains(pt)) {
            owner_->preview_pane_width_dip_ = FileManagerLayoutState::kDefaultPreviewPaneWidthDip;
            if (owner_->state_store_ != nullptr) {
                owner_->state_store_->SetPreviewPaneWidthDip(owner_->preview_pane_width_dip_);
            }
            owner_->ArrangeFiveZones();
            owner_->widget_host_.InvalidateAll();
            event.handled = true;
        }
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        (void)event;
        if (hovered_splitter_ != ActiveSplitterDrag::None) {
            const ActiveSplitterDrag prev_hov = hovered_splitter_;
            hovered_splitter_ = ActiveSplitterDrag::None;
            InvalidateSplitterRect(prev_hov);
        }
    }

    void DetachOwner() noexcept {
        owner_ = nullptr;
    }

private:
    void InvalidateSplitterRect(ActiveSplitterDrag sp_kind) {
        if (owner_ == nullptr || sp_kind == ActiveSplitterDrag::None) {
            return;
        }
        const RectF& sp_rc = (sp_kind == ActiveSplitterDrag::LeftNavSplitter)
            ? owner_->left_splitter_rect_dip_
            : owner_->right_splitter_rect_dip_;
        if (!sp_rc.IsEmpty()) {
            InvalidateLocalRect(sp_rc.Inflate(2.0f, 2.0f));
        }
    }

    FileExplorerWindow* owner_ = nullptr;
    ActiveSplitterDrag hovered_splitter_ = ActiveSplitterDrag::None;
};

// ============================================================================
// FileExplorerWindow Implementation
// ============================================================================

FileExplorerWindow::FileExplorerWindow() = default;

FileExplorerWindow::~FileExplorerWindow() noexcept {
    CloseAndDestroy();
}

void FileExplorerWindow::LockProcessWorkingDirectoryToSystem32() noexcept {
    // Lock process current working directory to %SystemRoot%\System32
    // so File Manager never holds an open CWD handle on any browsed folder.
    wchar_t sys_dir[MAX_PATH + 1]{};
    if (::GetSystemDirectoryW(sys_dir, MAX_PATH) > 0) {
        ::SetCurrentDirectoryW(sys_dir);
    }
}

bool FileExplorerWindow::InitializeAndShow(
    const ShellHostContext& host_ctx,
    FileManagerStateStore* state_store,
    shell_view::OleDragDropEngine* drag_drop_engine,
    std::wstring initial_path,
    std::vector<std::wstring> select_items,
    std::optional<ExplorerTabState> transferred_tab,
    std::optional<RectI> explicit_normal_bounds_px,
    std::optional<bool> explicit_maximized,
    HMONITOR preferred_monitor) {
    LockProcessWorkingDirectoryToSystem32();

    alive_token_ = std::make_shared<std::atomic<bool>>(true);
    is_closed_ = false;
    const auto alive = alive_token_;

    host_ctx_ = host_ctx;
    state_store_ = state_store;
    drag_drop_engine_ = drag_drop_engine;

    FileManagerWindowState win_state{};
    FileManagerLayoutState layout_state{};
    if (state_store_ != nullptr) {
        win_state = state_store_->GetWindowState();
        layout_state = state_store_->GetLayoutState();
    }
    nav_sidebar_width_dip_ = layout_state.nav_sidebar_width_dip;
    show_nav_pane_ = layout_state.show_nav_pane;
    show_command_bar_ = layout_state.show_command_bar;
    show_this_pc_quick_access_ = layout_state.show_this_pc_quick_access;
    preview_pane_width_dip_ = layout_state.preview_pane_width_dip;
    preview_pane_open_ = layout_state.preview_pane_open;

    const bool has_explicit_bounds =
        explicit_normal_bounds_px.has_value() && !explicit_normal_bounds_px->IsEmpty();
    if (has_explicit_bounds) {
        win_state.is_maximized = explicit_maximized.value_or(false);
        win_state.pos_x = explicit_normal_bounds_px->left;
        win_state.pos_y = explicit_normal_bounds_px->top;
    } else if (explicit_maximized.has_value()) {
        win_state.is_maximized = *explicit_maximized;
    }

    const HMONITOR saved_mon = ::MonitorFromPoint(
        POINT{win_state.pos_x, win_state.pos_y},
        MONITOR_DEFAULTTONEAREST);

    HMONITOR target_mon = saved_mon;
    bool redirected_to_preferred_monitor = false;
    if (!has_explicit_bounds && preferred_monitor != nullptr) {
        MONITORINFO pref_mi{};
        pref_mi.cbSize = sizeof(pref_mi);
        if (::GetMonitorInfoW(preferred_monitor, &pref_mi) != FALSE) {
            target_mon = preferred_monitor;
            redirected_to_preferred_monitor = (preferred_monitor != saved_mon);
        }
    }

    const uint32_t init_dpi = GetDpiForMonitorSafe(target_mon);
    int32_t w_px = has_explicit_bounds
        ? explicit_normal_bounds_px->Width()
        : DipToPhysical(win_state.width_dip, init_dpi);
    int32_t h_px = has_explicit_bounds
        ? explicit_normal_bounds_px->Height()
        : DipToPhysical(win_state.height_dip, init_dpi);
    int32_t pos_x = win_state.pos_x;
    int32_t pos_y = win_state.pos_y;

    if (!win_state.is_maximized || has_explicit_bounds || redirected_to_preferred_monitor) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (target_mon != nullptr && ::GetMonitorInfoW(target_mon, &mi) != FALSE) {
            const int32_t work_w = (std::max)(320, static_cast<int32_t>(mi.rcWork.right - mi.rcWork.left));
            const int32_t work_h = (std::max)(240, static_cast<int32_t>(mi.rcWork.bottom - mi.rcWork.top));
            w_px = std::clamp(w_px, 320, work_w);
            h_px = std::clamp(h_px, 240, work_h);
            if (has_explicit_bounds && !win_state.is_maximized) {
                const int32_t min_vis_x = (std::min)(w_px, DipToPhysical(120.0f, init_dpi));
                const int32_t min_vis_y = (std::min)(
                    h_px,
                    DipToPhysical(TabBarController::kTabBarHeightDip, init_dpi));
                pos_x = std::clamp(
                    pos_x,
                    static_cast<int32_t>(mi.rcWork.left) - w_px + min_vis_x,
                    static_cast<int32_t>(mi.rcWork.right) - min_vis_x);
                pos_y = std::clamp(
                    pos_y,
                    static_cast<int32_t>(mi.rcWork.top),
                    static_cast<int32_t>(mi.rcWork.bottom) - min_vis_y);
            } else if (redirected_to_preferred_monitor) {
                pos_x = static_cast<int32_t>(mi.rcWork.left) + (work_w - w_px) / 2;
                pos_y = static_cast<int32_t>(mi.rcWork.top) + (work_h - h_px) / 2;
            } else {
                pos_x = std::clamp(
                    pos_x,
                    static_cast<int32_t>(mi.rcWork.left),
                    static_cast<int32_t>(mi.rcWork.right) - w_px);
                pos_y = std::clamp(
                    pos_y,
                    static_cast<int32_t>(mi.rcWork.top),
                    static_cast<int32_t>(mi.rcWork.bottom) - h_px);
            }

            // Cascade new window slightly when another open FileExplorerWindow occupies the same top-left
            std::vector<POINT> existing_origins;
            if (!has_explicit_bounds && !win_state.is_maximized) {
                ::EnumThreadWindows(
                    ::GetCurrentThreadId(),
                    [](HWND h, LPARAM lp) -> BOOL {
                        if (!::IsWindowVisible(h) || ::IsIconic(h) || ::IsZoomed(h)) {
                            return TRUE;
                        }
                        wchar_t cls[64]{};
                        if (::GetClassNameW(h, cls, static_cast<int>(std::size(cls))) > 0 &&
                            std::wstring_view(cls) == kExplorerWindowClassName) {
                            RECT rc{};
                            if (::GetWindowRect(h, &rc) != FALSE) {
                                reinterpret_cast<std::vector<POINT>*>(lp)->push_back(POINT{rc.left, rc.top});
                            }
                        }
                        return TRUE;
                    },
                    reinterpret_cast<LPARAM>(&existing_origins));
            }

            if (!existing_origins.empty()) {
                const int32_t step_px = (std::max)(16, DipToPhysical(28.0f, init_dpi));
                const int32_t snap_tol_px = (std::max)(8, DipToPhysical(12.0f, init_dpi));
                const int32_t wrap_margin_px = (std::max)(16, DipToPhysical(32.0f, init_dpi));

                for (int attempt = 0; attempt < 12; ++attempt) {
                    bool collides = false;
                    for (const POINT& pt : existing_origins) {
                        if (std::abs(pt.x - pos_x) <= snap_tol_px &&
                            std::abs(pt.y - pos_y) <= snap_tol_px) {
                            collides = true;
                            break;
                        }
                    }
                    if (!collides) {
                        break;
                    }
                    pos_x += step_px;
                    pos_y += step_px;
                    if (pos_x + w_px > mi.rcWork.right || pos_y + h_px > mi.rcWork.bottom) {
                        const int32_t stagger = ((attempt + 1) % 4) * (step_px / 2);
                        pos_x = std::clamp(
                            static_cast<int32_t>(mi.rcWork.left) + wrap_margin_px + stagger,
                            static_cast<int32_t>(mi.rcWork.left),
                            static_cast<int32_t>(mi.rcWork.right) - w_px);
                        pos_y = std::clamp(
                            static_cast<int32_t>(mi.rcWork.top) + wrap_margin_px,
                            static_cast<int32_t>(mi.rcWork.top),
                            static_cast<int32_t>(mi.rcWork.bottom) - h_px);
                    }
                }
            }
        }
    }

    os::WindowCreateParams create_params{};
    create_params.class_name = kExplorerWindowClassName;
    create_params.window_name = std::wstring(Tr(StringId::FileMgrThisPc));
    create_params.style =
        (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU) | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    create_params.ex_style = WS_EX_APPWINDOW;
    create_params.bounds = RectI::FromXYWH(pos_x, pos_y, w_px, h_px);

    if (!Create(create_params)) {
        return false;
    }

    HWND hwnd = GetHwnd();
    StampWindowAumid(hwnd);

    // Disable Win11 DWM default top-level open/close/min/max transition animations
    // (preserves rounded corners, shadow, and Snap Layouts while making window open instant).
    const BOOL disable_dwm_transitions = TRUE;
    (void)::DwmSetWindowAttribute(
        hwnd,
        DWMWA_TRANSITIONS_FORCEDISABLED,
        &disable_dwm_transitions,
        sizeof(disable_dwm_transitions));

    // Suppress all native Win32/DWM titlebar caption text, system icon, and min/max/close buttons
    // while retaining WS_OVERLAPPEDWINDOW + DWM rounded corners + shadow + Win11 Snap Layouts.
    const DWORD wtnca_flags =
        WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON | WTNCA_NOSYSMENU | WTNCA_NOMIRRORHELP;
    (void)::SetWindowThemeNonClientAttributes(hwnd, wtnca_flags, WTNCA_VALIDBITS);

    const MARGINS dwm_margins{0, 0, 0, 1};
    (void)::DwmExtendFrameIntoClientArea(hwnd, &dwm_margins);

    ::SetWindowPos(
        hwnd,
        nullptr,
        0,
        0,
        0,
        0,
        SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    const SizeI client_px = GetClientSizePx();
    if (host_ctx_.themeManager != nullptr) {
        const auto theme = host_ctx_.themeManager->GetResolvedTheme();
        surface_.SetOpaqueAlphaMode(!core::ThemeManager::IsGlassStyleActive(theme, true));
    }
    surface_.SetDirtyRectEnabled(true);
    if (!surface_.Initialize(
            host_ctx_.renderEngine,
            hwnd,
            (std::max)(1, client_px.width),
            (std::max)(1, client_px.height),
            GetDpi())) {
        Destroy();
        return false;
    }

    widget_host_.BindWindowAndSurface(
        hwnd,
        &surface_,
        host_ctx_.renderEngine,
        host_ctx_.brushFontCache,
        host_ctx_.texturePool);
    widget_host_.SetDpi(GetDpi());
    widget_host_.SetInvalidateCallback([this, alive](const RectF&) {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        if (IsValid()) {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    });

    enumerator_.Initialize(
        host_ctx_.threadPool,
        host_ctx_.eventBus,
        host_ctx_.configCenter,
        host_ctx_.desktopModel);

    enumerator_.SetSnapshotReadyCallback(
        [this, alive](std::shared_ptr<const DirectorySnapshot> snapshot) {
            if (!alive || !alive->load(std::memory_order_acquire) || !snapshot) {
                return;
            }
            bool restore_focus_after_bind = false;
            bool restore_focus_kb = false;
            if (pending_directory_transition_) {
                pending_directory_transition_ = false;
                if (IsValid()) {
                    ::KillTimer(GetHwnd(), kTimerIdNavTransitionFallback);
                }
                const ui::Widget* prev_focused = widget_host_.GetFocusedWidget();
                restore_focus_kb = widget_host_.IsFocusFromKeyboard();
                restore_focus_after_bind =
                    (prev_focused == nullptr) ||
                    (prev_focused == custom_center_view_.get()) ||
                    (prev_focused == file_list_viewport_.get());
                if (custom_center_view_) {
                    custom_center_view_->SetVisible(false);
                }
                if (file_list_viewport_) {
                    file_list_viewport_->SetVisible(true);
                }
                ArrangeFiveZones();
            }
            if (tab_bar_) {
                tab_bar_->UpdateActiveTabSnapshot(snapshot);
            }
            if (const auto* active_tab = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
                active_tab != nullptr &&
                HasNonWhitespace(active_tab->search_query) &&
                !IsSpecialVirtualViewPath(active_tab->current_path) &&
                NormalizedFolderPathsEqual(snapshot->folder_path, active_tab->current_path) &&
                on_search_dispatched_) {
                if (!snapshot->is_partial_progressive) {
                    CancelSearchTrack2DebounceTimer();
                    pending_restore_anchor_ = false;
                    pending_scroll_y_dip_ = 0.0f;
                    pending_select_paths_.clear();
                    pending_focused_path_.clear();
                    pending_center_selection_ = false;
                }
                on_search_dispatched_(
                    active_tab->current_path,
                    active_tab->search_query,
                    !snapshot->is_partial_progressive,
                    snapshot->is_incremental_watcher_update);
                RenderFrame();
                return;
            }
            if (file_list_viewport_) {
                const bool restore = pending_restore_anchor_ || snapshot->is_incremental_watcher_update;
                const bool should_focus_after_center =
                    pending_center_selection_ && !snapshot->is_partial_progressive &&
                    !snapshot->is_incremental_watcher_update;
                file_list_viewport_->BindSnapshot(
                    snapshot,
                    restore,
                    pending_scroll_y_dip_,
                    pending_select_paths_,
                    pending_focused_path_,
                    pending_center_selection_);
                if (snapshot->is_incremental_watcher_update) {
                    if (!pending_select_paths_.empty() &&
                        SnapshotContainsAllTargetPaths(*snapshot, pending_select_paths_)) {
                        const bool center = pending_center_selection_;
                        file_list_viewport_->SelectAndScrollToPaths(pending_select_paths_, center);
                        pending_restore_anchor_ = false;
                        pending_scroll_y_dip_ = 0.0f;
                        pending_select_paths_.clear();
                        pending_focused_path_.clear();
                        pending_center_selection_ = false;
                        if (center) {
                            file_list_viewport_->RequestFocus();
                        }
                    } else if (!snapshot->is_partial_progressive && !snapshot->backing_arena_owner) {
                        // A completed watcher refresh performed a full directory scan (and cancelled
                        // any prior non-incremental refresh); clear pending state so missing targets
                        // cannot leave pending_select_paths_ / pending_center_selection_ stuck.
                        pending_restore_anchor_ = false;
                        pending_scroll_y_dip_ = 0.0f;
                        pending_select_paths_.clear();
                        pending_focused_path_.clear();
                        pending_center_selection_ = false;
                    }
                } else if (!snapshot->is_partial_progressive) {
                    pending_restore_anchor_ = false;
                    pending_scroll_y_dip_ = 0.0f;
                    pending_select_paths_.clear();
                    pending_focused_path_.clear();
                    pending_center_selection_ = false;
                }
                if (should_focus_after_center) {
                    file_list_viewport_->RequestFocus();
                } else if (restore_focus_after_bind) {
                    FocusActiveCenterView(restore_focus_kb);
                }
            }
            if (nav_sidebar_ &&
                !snapshot->is_partial_progressive &&
                !snapshot->is_search_result &&
                !snapshot->is_zip_archive_view &&
                (snapshot->status == EnumerationStatus::Ok ||
                 snapshot->status == EnumerationStatus::Empty) &&
                !snapshot->folder_path.empty() &&
                snapshot->folder_path != shell_view::kVirtualPathDesktop &&
                !(host_ctx_.desktopModel != nullptr &&
                  host_ctx_.desktopModel->IsDesktopFolderPath(snapshot->folder_path))) {
                const bool has_subfolders = std::any_of(
                    snapshot->entries.begin(),
                    snapshot->entries.end(),
                    [](const DirectoryEntry& e) { return e.is_directory && !e.is_virtual_node; });
                const bool is_real_watcher_update =
                    snapshot->is_incremental_watcher_update && !snapshot->backing_arena_owner;
                nav_sidebar_->SyncDirectoryHasSubfolders(
                    snapshot->folder_path,
                    has_subfolders,
                    is_real_watcher_update);
            }
            SyncCommandBarState();
            RenderFrame();
        });

    BuildUiTree();
    ApplyThemeAndMaterial();
    RegisterWindowOleDropTarget();

    // Zero-Idle Overhead: arm one-shot 520ms trailing debounce timer ONLY when state_store_ mutates!
    if (state_store_ != nullptr) {
        state_dirty_listener_id_ = state_store_->AddDirtyListener([this, alive]() {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (IsValid()) {
                ::SetTimer(GetHwnd(), kTimerIdStateFlushDebounce, kStateDebounceTimerMs, nullptr);
            }
        });
    }

    if (host_ctx_.eventBus != nullptr) {
        view_options_sub_ = host_ctx_.eventBus->SubscribeScoped<events::ShellViewOptionsChangedEvent>(
            [this, alive](const events::ShellViewOptionsChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (tab_bar_) {
                    tab_bar_->InvalidateInactiveTabSnapshots();
                }
                SyncCommandBarState();
                enumerator_.RefreshCurrentDirectoryAsync(true);
            });

        item_checkboxes_sub_ = host_ctx_.eventBus->SubscribeScoped<events::ItemCheckboxesChangedEvent>(
            [this, alive](const events::ItemCheckboxesChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                SyncCommandBarState();
                RenderFrame();
            });

        desktop_changed_sub_ = host_ctx_.eventBus->SubscribeScoped<events::DesktopNamespaceChangedEvent>(
            [this, alive](const events::DesktopNamespaceChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (const auto* active = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr) {
                    if (active->current_path == shell_view::kVirtualPathDesktop ||
                        (host_ctx_.desktopModel != nullptr &&
                         host_ctx_.desktopModel->IsDesktopFolderPath(active->current_path))) {
                        // Coalesce burst notifications on the main thread so at most 1 MTA refresh runs per batch.
                        if (!desktop_refresh_coalesce_pending_) {
                            desktop_refresh_coalesce_pending_ = true;
                            host_ctx_.eventBus->PostCallbackToMainThread([this, alive]() {
                                if (!alive || !alive->load(std::memory_order_acquire)) {
                                    return;
                                }
                                desktop_refresh_coalesce_pending_ = false;
                                if (const auto* tab = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr) {
                                    if (tab->current_path == shell_view::kVirtualPathDesktop ||
                                        (host_ctx_.desktopModel != nullptr &&
                                         host_ctx_.desktopModel->IsDesktopFolderPath(tab->current_path))) {
                                        enumerator_.RefreshCurrentDirectoryAsync(true);
                                    }
                                }
                            });
                        }
                    }
                }
            });

        assoc_changed_sub_ = host_ctx_.eventBus->SubscribeScoped<events::FileAssociationChangedEvent>(
            [this, alive](const events::FileAssociationChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (tab_bar_) {
                    tab_bar_->InvalidateInactiveTabSnapshots();
                }
                enumerator_.RefreshCurrentDirectoryAsync(true);
                if (HWND hwnd = GetHwnd(); hwnd != nullptr && ::IsWindow(hwnd)) {
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                }
            });

        icon_changed_sub_ = host_ctx_.eventBus->SubscribeScoped<events::ShellItemIconChangedEvent>(
            [this, alive](const events::ShellItemIconChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (tab_bar_) {
                    tab_bar_->InvalidateInactiveTabSnapshots();
                }

                bool has_drive_icon_change = ev.paths.empty();
                if (!ev.paths.empty()) {
                    for (const auto& changed : ev.paths) {
                        const std::wstring clean_p = os::FileSystemUtils::StripExtendedLengthPrefix(changed);
                        const wchar_t letter = os::DriveStorageUtils::TryExtractDriveLetter(clean_p);
                        if (letter >= L'A' && letter <= L'Z' &&
                            (clean_p.size() == 2 ||
                             (clean_p.size() == 3 && (clean_p[2] == L'\\' || clean_p[2] == L'/')))) {
                            has_drive_icon_change = true;
                            break;
                        }
                    }
                }

                bool affects_active = ev.paths.empty() || has_drive_icon_change;
                if (!affects_active && tab_bar_ != nullptr) {
                    if (const ExplorerTabState* active_tab = tab_bar_->GetActiveTab()) {
                        std::vector<std::wstring> active_roots;
                        if (active_tab->current_path == shell_view::kVirtualPathDesktop &&
                            host_ctx_.desktopModel != nullptr) {
                            if (!host_ctx_.desktopModel->GetPersonalDesktopPath().empty()) {
                                active_roots.push_back(host_ctx_.desktopModel->GetPersonalDesktopPath().wstring());
                            }
                            if (!host_ctx_.desktopModel->GetPublicDesktopPath().empty()) {
                                active_roots.push_back(host_ctx_.desktopModel->GetPublicDesktopPath().wstring());
                            }
                        } else if (!active_tab->current_path.empty()) {
                            active_roots.push_back(
                                os::FileSystemUtils::StripExtendedLengthPrefix(active_tab->current_path));
                        }

                        auto path_matches_dir_or_child =
                            [](const std::wstring& dir, const std::wstring& raw_p) -> bool {
                            if (dir.empty() || raw_p.empty()) {
                                return false;
                            }
                            std::wstring p = os::FileSystemUtils::StripExtendedLengthPrefix(raw_p);
                            if (NormalizedFolderPathsEqual(dir, p)) {
                                return true;
                            }
                            const size_t sep = p.find_last_of(L"\\/");
                            if (sep != std::wstring::npos && sep > 0) {
                                std::wstring parent = p.substr(0, sep);
                                if (parent.size() == 2 && parent[1] == L':') {
                                    parent.push_back(L'\\');
                                }
                                if (NormalizedFolderPathsEqual(dir, parent)) {
                                    return true;
                                }
                            }
                            return false;
                        };

                        for (const auto& root : active_roots) {
                            for (const auto& changed : ev.paths) {
                                if (path_matches_dir_or_child(root, changed)) {
                                    affects_active = true;
                                    break;
                                }
                            }
                            if (affects_active) {
                                break;
                            }
                        }
                    }
                }

                if (has_drive_icon_change) {
                    if (custom_center_view_) {
                        custom_center_view_->Invalidate();
                    }
                    if (nav_sidebar_) {
                        nav_sidebar_->Invalidate();
                    }
                    if (tab_bar_) {
                        tab_bar_->Invalidate();
                    }
                }

                if (affects_active) {
                    // Icon/attribute notifications only need a visible viewport repaint;
                    // directory structural changes are handled by DirectoryEnumerator / DesktopNamespaceModel.
                    if (file_list_viewport_) {
                        file_list_viewport_->Invalidate();
                    }
                    if (custom_center_view_) {
                        custom_center_view_->Invalidate();
                    }
                    if (HWND hwnd = GetHwnd(); hwnd != nullptr && ::IsWindow(hwnd)) {
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
            });

        drive_topology_sub_ = host_ctx_.eventBus->SubscribeScoped<events::ShellDriveTopologyChangedEvent>(
            [this, alive](const events::ShellDriveTopologyChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                const DWORD touched = ev.arrival_mask | ev.removal_mask;
                std::vector<std::wstring> icon_inval_paths;
                for (int i = 0; i < 26; ++i) {
                    if ((touched & (1u << i)) != 0) {
                        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
                        os::DriveStorageUtils::InvalidateCachedDriveInfo(letter);
                        DirectoryEnumerator::InvalidateCachedDriveLabel(letter);
                        icon_inval_paths.push_back(std::wstring{letter, L':', L'\\'});
                    }
                }
                if (!icon_inval_paths.empty() && host_ctx_.iconPipeline != nullptr) {
                    host_ctx_.iconPipeline->InvalidatePaths(icon_inval_paths);
                }
                if (ev.removal_mask != 0 && tab_bar_) {
                    for (int i = 0; i < 26; ++i) {
                        if ((ev.removal_mask & (1u << i)) != 0) {
                            (void)tab_bar_->EvacuateTabsOnDrive(static_cast<wchar_t>(L'A' + i));
                        }
                    }
                }
                if (ev.arrival_mask != 0 && tab_bar_) {
                    if (const ExplorerTabState* active_tab = tab_bar_->GetActiveTab()) {
                        const wchar_t active_drv =
                            os::DriveStorageUtils::TryExtractDriveLetter(active_tab->current_path);
                        if (active_drv >= L'A' && active_drv <= L'Z' &&
                            (ev.arrival_mask & (1u << (active_drv - L'A'))) != 0) {
                            OnActiveTabSwitched(*active_tab, false);
                        }
                    }
                }
                if (on_device_change_) {
                    const WPARAM synthetic_wp = (ev.removal_mask != 0 && ev.arrival_mask == 0)
                        ? static_cast<WPARAM>(DBT_DEVICEREMOVECOMPLETE)
                        : static_cast<WPARAM>(DBT_DEVICEARRIVAL);
                    DEV_BROADCAST_VOLUME vol{};
                    vol.dbcv_size = sizeof(vol);
                    vol.dbcv_devicetype = DBT_DEVTYP_VOLUME;
                    vol.dbcv_unitmask = touched;
                    vol.dbcv_flags = ev.is_media_change ? DBTF_MEDIA : 0;
                    on_device_change_(
                        synthetic_wp,
                        (touched != 0) ? reinterpret_cast<LPARAM>(&vol) : 0);
                }
                if (nav_sidebar_) {
                    nav_sidebar_->RefreshSidebarEntries();
                }
                if (tab_bar_) {
                    tab_bar_->RefreshTabTitles();
                }
                SyncCommandBarState();
                RenderFrame();
            });

        namespace_changed_sub_ = host_ctx_.eventBus->SubscribeScoped<events::ShellThisPcNamespaceChangedEvent>(
            [this, alive](const events::ShellThisPcNamespaceChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (nav_sidebar_) {
                    nav_sidebar_->RefreshDriveLabelsFromCache();
                }
                RenderFrame();
            });

        portable_devices_changed_sub_ = host_ctx_.eventBus->SubscribeScoped<events::ShellPortableDevicesChangedEvent>(
            [this, alive](const events::ShellPortableDevicesChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (tab_bar_) {
                    for (const auto& tok : ev.changed_device_tokens) {
                        if (!shell_view::PortableDeviceManager::FindCachedByToken(tok).has_value()) {
                            (void)tab_bar_->EvacuateTabsOnPortableDevice(tok);
                        }
                    }
                    if (const ExplorerTabState* active_tab = tab_bar_->GetActiveTab()) {
                        shell_view::PortableDeviceParsedPath parsed{};
                        if (shell_view::PortableDeviceManager::TryParsePath(active_tab->current_path, parsed)) {
                            if (!shell_view::PortableDeviceManager::FindCachedByToken(parsed.device_token).has_value()) {
                                (void)tab_bar_->EvacuateTabsOnPortableDevice(parsed.device_token);
                            } else if (parsed.is_device_root) {
                                // Device may have just switched from charge-only to MTP file transfer: refresh storages.
                                RefreshActiveView();
                            }
                        }
                    }
                    tab_bar_->RefreshTabTitles();
                }
                if (nav_sidebar_) {
                    nav_sidebar_->RefreshSidebarEntries();
                }
                SyncCommandBarState();
                RenderFrame();
            });

        drive_label_sub_ = host_ctx_.eventBus->SubscribeScoped<events::ShellDriveLabelChangedEvent>(
            [this, alive](const events::ShellDriveLabelChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                DirectoryEnumerator::UpdateCachedDriveLabel(ev.drive_letter, ev.new_label);
                if (nav_sidebar_) {
                    nav_sidebar_->RefreshDriveLabelsFromCache();
                }
                if (tab_bar_) {
                    tab_bar_->RefreshTabTitles();
                    if (const ExplorerTabState* active_tab = tab_bar_->GetActiveTab()) {
                        if (IsValid()) {
                            ::SetWindowTextW(GetHwnd(), active_tab->title.c_str());
                        }
                        const wchar_t upper = static_cast<wchar_t>(std::towupper(ev.drive_letter));
                        if (address_bar_ && !address_bar_->IsInAddressEditMode() &&
                            os::DriveStorageUtils::TryExtractDriveLetter(active_tab->current_path) == upper) {
                            address_bar_->SetCurrentPath(active_tab->current_path, active_tab->title);
                        }
                    }
                }
                RenderFrame();
            });
    }

    if (!counted_open_window_) {
        s_open_explorer_windows_.fetch_add(1, std::memory_order_acq_rel);
        counted_open_window_ = true;
    }

    // Open initial tab or adopt transferred tab ("Move Tab to New Window")
    if (transferred_tab.has_value()) {
        tab_bar_->AdoptTransferredTab(std::move(*transferred_tab), true);
    } else {
        if (initial_path.empty()) {
            initial_path = shell_view::kVirtualPathThisPc;
            if (host_ctx_.configCenter != nullptr) {
                const auto fm_cfg = host_ctx_.configCenter->GetConfig().file_manager;
                if (fm_cfg.default_start_page == "desktop") {
                    initial_path = shell_view::kVirtualPathDesktop;
                } else if (fm_cfg.default_start_page == "custom_path" &&
                           !fm_cfg.custom_start_path.empty()) {
                    initial_path = fm_cfg.custom_start_path;
                }
            }
        }
        if (!select_items.empty()) {
            pending_restore_anchor_ = true;
            pending_select_paths_ = std::move(select_items);
            pending_focused_path_ = pending_select_paths_.front();
            pending_center_selection_ = true;
        }
        tab_bar_->AddNewTab(std::move(initial_path), true);
    }

    ArrangeFiveZones();

    if (win_state.is_maximized) {
        (void)SetCloaked(true);
        Show(SW_SHOWMAXIMIZED);
        ClearGdiRedirectionBitmap();
        RenderFrame();
        (void)SetCloaked(false);
        (void)ForceActivateWindow();
    } else {
        ClearGdiRedirectionBitmap();
        RenderFrame();
        Show(SW_SHOWNORMAL);
    }
    ::SetForegroundWindow(hwnd);
    return true;
}

void FileExplorerWindow::CloseAndDestroy() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    if (is_closed_) {
        return;
    }
    is_closed_ = true;
    gdi_snapshot_frozen_ = false;
    ReleaseFrozenGdiSnapshot();

    view_options_sub_.Reset();
    item_checkboxes_sub_.Reset();
    desktop_changed_sub_.Reset();
    assoc_changed_sub_.Reset();
    icon_changed_sub_.Reset();
    drive_topology_sub_.Reset();
    drive_label_sub_.Reset();
    namespace_changed_sub_.Reset();
    portable_devices_changed_sub_.Reset();

    if (state_store_ != nullptr && state_dirty_listener_id_ != 0) {
        state_store_->RemoveDirtyListener(state_dirty_listener_id_);
        state_dirty_listener_id_ = 0;
    }

    HWND hwnd = GetHwnd();
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(hwnd);
        SaveWindowGeometryToStateStore();
        if (IsValid()) {
            ::ShowWindow(GetHwnd(), SW_HIDE);
        }
        ::KillTimer(hwnd, kTimerIdStateFlushDebounce);
        ::KillTimer(hwnd, kTimerIdNavTransitionFallback);
        ::KillTimer(hwnd, kSearchTrack2DebounceTimerId);
        ::KillTimer(hwnd, kSlowRenameTimerId);
        search_track2_debounce_armed_ = false;
        if (drag_drop_engine_ != nullptr) {
            drag_drop_engine_->RevokeWindowDropTarget(hwnd);
        }
    }

    if (address_bar_) {
        address_bar_->DismissSubfolderPopup();
        address_bar_->DismissAutocompletePopup();
        address_bar_->BindPopupOverlayContainer(nullptr);
        address_bar_->BindEnumerator(nullptr);
        address_bar_->BindIconPipeline(nullptr);
    }
    if (tab_bar_) {
        tab_bar_->BindIconPipeline(nullptr);
    }
    if (nav_sidebar_) {
        nav_sidebar_->Shutdown();
    }
    if (file_list_viewport_) {
        file_list_viewport_->Shutdown();
    }
    enumerator_.Shutdown();

    if (root_widget_) {
        root_widget_->DetachOwner();
    }
    widget_host_.SetRootWidget(nullptr);
    widget_host_.SetInvalidateCallback(nullptr);

    if (custom_center_view_ && root_widget_) {
        root_widget_->RemoveChild(custom_center_view_);
    }
    if (preview_pane_widget_ && root_widget_) {
        root_widget_->RemoveChild(preview_pane_widget_);
    }

    preview_pane_widget_.reset();
    custom_center_view_.reset();
    file_list_viewport_.reset();
    nav_sidebar_.reset();
    command_bar_.reset();
    address_bar_.reset();
    tab_bar_.reset();
    root_widget_.reset();
    btn_status_details_view_.reset();
    btn_status_grid_view_.reset();
    btn_status_preview_pane_.reset();

    on_preview_target_changed_ = nullptr;
    special_view_router_ = nullptr;
    on_search_dispatched_ = nullptr;
    on_search_sort_override_changed_ = nullptr;
    on_device_change_ = nullptr;
    on_custom_view_refresh_ = nullptr;
    on_custom_view_actions_menu_ = nullptr;
    on_custom_view_properties_ = nullptr;
    on_custom_view_rename_ = nullptr;
    on_custom_view_ole_drop_hit_test_ = nullptr;
    on_open_new_window_ = nullptr;
    on_window_closed_ = nullptr;
    on_show_this_pc_quick_access_changed_ = nullptr;

    if (state_store_ != nullptr) {
        (void)state_store_->FlushNow(false);
    }

    surface_.Shutdown();
    if (IsValid()) {
        Destroy();
    }

    if (counted_open_window_) {
        counted_open_window_ = false;
        s_open_explorer_windows_.fetch_sub(1, std::memory_order_acq_rel);
    }
}

// ============================================================================
// Five-Zone UI Tree Construction & Layout
// ============================================================================

void FileExplorerWindow::BuildUiTree() {
    root_widget_ = std::make_shared<ExplorerRootWidget>(this);
    tab_bar_ = std::make_shared<TabBarController>();
    address_bar_ = std::make_shared<AddressBreadcrumbBar>();
    command_bar_ = std::make_shared<ExplorerCommandBar>();
    nav_sidebar_ = std::make_shared<NavigationSidebarView>();
    file_list_viewport_ = std::make_shared<FileListViewport>();

    tab_bar_->BindIconPipeline(host_ctx_.iconPipeline);
    address_bar_->BindEnumerator(&enumerator_);
    address_bar_->BindIconPipeline(host_ctx_.iconPipeline);
    address_bar_->SetPreviewPaneOpen(preview_pane_open_);

    nav_sidebar_->SetStateStore(state_store_);
    nav_sidebar_->SetOnCloudNavVisibilityChanged([this]() {
        if (on_cloud_nav_visibility_changed_) {
            on_cloud_nav_visibility_changed_();
        }
    });
    nav_sidebar_->SetOnThisPcDriveVisibilityChanged([this]() {
        if (on_this_pc_drive_visibility_changed_) {
            on_this_pc_drive_visibility_changed_();
        }
    });
    nav_sidebar_->Initialize(
        host_ctx_.configCenter,
        host_ctx_.eventBus,
        host_ctx_.threadPool,
        host_ctx_.pinnedMgr,
        host_ctx_.desktopModel,
        host_ctx_.fileOpEngine,
        host_ctx_.contextMenuHost,
        host_ctx_.iconPipeline);

    file_list_viewport_->Initialize(
        host_ctx_.configCenter,
        host_ctx_.eventBus,
        host_ctx_.threadPool,
        state_store_,
        host_ctx_.iconPipeline,
        host_ctx_.fileOpEngine,
        host_ctx_.contextMenuHost,
        host_ctx_.pinnedMgr,
        host_ctx_.desktopModel,
        host_ctx_.brushFontCache);

    // Status Bar right-side view mode & preview pane toggle buttons
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    auto make_sb_btn = [](FluentIconGlyph glyph, std::wstring tip) {
        auto b = std::make_shared<ui::ButtonControl>(L"", ui::ButtonVisualStyle::Subtle);
        b->SetContentLayout(ui::ButtonContentLayout::IconOnly);
        b->SetIconGlyph(glyph, 13.0f);
        b->SetCornerRadius(4.0f);
        b->SetFocusable(false);
        b->SetTooltipText(std::move(tip));
        return b;
    };

    btn_status_details_view_ = make_sb_btn(
        FluentIconGlyph::ViewList,
        is_en ? L"Details view" : ZhUiC(L"详细信息视图"));
    btn_status_grid_view_ = make_sb_btn(
        FluentIconGlyph::ViewGrid,
        is_en ? L"Grid icons view" : ZhUiC(L"网格图标视图"));
    btn_status_preview_pane_ = make_sb_btn(
        FluentIconGlyph::PreviewPane,
        is_en ? L"Preview pane (Alt+P)" : ZhUiC(L"预览窗格 (Alt+P)"));
    btn_status_preview_pane_->SetToggleMode(true);
    btn_status_preview_pane_->SetChecked(preview_pane_open_);

    const bool is_details = (file_list_viewport_->GetViewMode() == FileExplorerViewMode::Details);
    btn_status_details_view_->SetChecked(is_details);
    btn_status_grid_view_->SetChecked(!is_details);

    btn_status_details_view_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        file_list_viewport_->SetViewMode(FileExplorerViewMode::Details, true);
    });
    btn_status_grid_view_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        file_list_viewport_->SetViewMode(FileExplorerViewMode::LargeIcons, true);
    });
    btn_status_preview_pane_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        SetPreviewPaneOpen(sender->IsChecked());
    });

    // Wire TabBarController callbacks
    tab_bar_->SetOnCaptureViewportState([this](ExplorerTabState& tab) {
        if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
            file_list_viewport_->CaptureViewportAnchor(
                tab.scroll_offset_y_dip,
                tab.selected_item_paths,
                tab.focused_item_path);
        }
    });

    tab_bar_->SetOnActiveTabChanged([this](const ExplorerTabState& active_tab, bool restore_anchor) {
        OnActiveTabSwitched(active_tab, restore_anchor);
    });

    tab_bar_->SetOnMoveTabToNewWindow([this](ExplorerTabState detached_tab) {
        if (on_open_new_window_) {
            on_open_new_window_(detached_tab.current_path, std::move(detached_tab));
        }
    });

    tab_bar_->SetOnDetachedTabDragUpdate([this](const TabDragPreviewInfo& info) {
        if (on_detached_tab_drag_update_) {
            on_detached_tab_drag_update_(this, info);
        }
    });

    tab_bar_->SetOnDetachedTabDragEnd(
        [this](
            size_t tab_index,
            PointI cursor_screen_px,
            float anchor_ratio_x,
            float anchor_ratio_y,
            bool cancelled) {
            if (on_detached_tab_drag_end_) {
                on_detached_tab_drag_end_(
                    this,
                    tab_index,
                    cursor_screen_px,
                    anchor_ratio_x,
                    anchor_ratio_y,
                    cancelled);
            }
        });

    tab_bar_->SetOnLastTabClosed([this]() {
        if (IsValid()) {
            ::PostMessageW(GetHwnd(), WM_CLOSE, 0, 0);
        }
    });

    tab_bar_->SetOnWindowCommand([this](uint32_t sys_cmd) {
        if (!IsValid()) {
            return;
        }
        if (sys_cmd == SC_MINIMIZE) {
            core::SwapChainSurface::NotifyWindowBeforeMinimize(GetHwnd());
            ::ShowWindow(GetHwnd(), SW_MINIMIZE);
        } else if (sys_cmd == SC_MAXIMIZE) {
            ::ShowWindow(GetHwnd(), SW_MAXIMIZE);
        } else if (sys_cmd == SC_RESTORE) {
            ::ShowWindow(GetHwnd(), SW_RESTORE);
        } else if (sys_cmd == SC_CLOSE) {
            ::PostMessageW(GetHwnd(), WM_CLOSE, 0, 0);
        }
    });
    tab_bar_->SetOnEscapeToContent([this]() {
        FocusActiveCenterView(true);
    });

    // Wire AddressBreadcrumbBar callbacks
    address_bar_->SetOnReturnFocusToContent([this](bool from_keyboard) {
        FocusActiveCenterView(from_keyboard);
    });
    address_bar_->SetOnBackClicked([this]() { (void)tab_bar_->GoBack(); });
    address_bar_->SetOnForwardClicked([this]() { (void)tab_bar_->GoForward(); });
    address_bar_->SetOnUpClicked([this]() { (void)tab_bar_->GoUp(); });
    address_bar_->SetOnRefreshClicked([this]() { RefreshActiveView(); });
    address_bar_->SetOnNavigateRequested([this](const std::wstring& path) {
        HandleNavigationRequest(path, SidebarOpenDisposition::CurrentTab);
    });
    address_bar_->SetOnNavigateNewTabRequested([this](const std::wstring& path) {
        HandleNavigationRequest(path, SidebarOpenDisposition::NewBackgroundTab);
    });
    address_bar_->SetOnAddressSubmitted([this](const std::wstring& path) {
        HandleAddressBarSubmit(path);
    });
    address_bar_->SetOnActionsClicked([this](const ui::PopupMenuPlacement& placement) {
        OpenToolbarActionsMenu(placement);
    });
    address_bar_->SetOnPreviewPaneToggled([this](bool open) {
        SetPreviewPaneOpen(open);
    });
    address_bar_->SetOnEjectDriveClicked([this](wchar_t drive_letter) {
        if (drive_letter == 0) {
            return;
        }
        if (custom_cmd_adapter_.eject_drive) {
            custom_cmd_adapter_.eject_drive(drive_letter);
        } else if (nav_sidebar_) {
            nav_sidebar_->EjectRemovableDriveAsync(drive_letter);
        }
    });
    address_bar_->SetOnSearchQueryChanged([this](const std::wstring& query, bool committed) {
        CancelSearchTrack2DebounceTimer();
        auto* active = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
        if (active == nullptr) {
            return;
        }
        active->search_query = query;

        const bool has_query = HasNonWhitespace(query);
        if (has_query && pending_directory_transition_ &&
            !IsSpecialVirtualViewPath(active->current_path)) {
            pending_directory_transition_ = false;
            if (IsValid()) {
                ::KillTimer(GetHwnd(), kTimerIdNavTransitionFallback);
            }
        }

        if (!has_query) {
            if (on_search_dispatched_) {
                on_search_dispatched_(active->current_path, L"", false, false);
            }
            SyncCommandBarState();
            return;
        }

        if (committed) {
            if (on_search_dispatched_) {
                on_search_dispatched_(active->current_path, active->search_query, true, false);
            }
            SyncCommandBarState();
            return;
        }

        if (on_search_dispatched_) {
            on_search_dispatched_(active->current_path, query, false, false);
        }
        SyncCommandBarState();
        if (IsValid() && !IsRecycleBinVirtualPath(active->current_path)) {
            const bool is_broad_scope =
                IsThisPcVirtualPath(active->current_path) ||
                (active->current_path.size() <= 3 &&
                 os::DriveStorageUtils::TryExtractDriveLetter(active->current_path) != 0);
            const UINT debounce_ms = is_broad_scope
                ? kSearchTrack2BroadScopeDebounceMs
                : kSearchTrack2DebounceMs;
            if (::SetTimer(
                    GetHwnd(),
                    kSearchTrack2DebounceTimerId,
                    debounce_ms,
                    nullptr) != 0) {
                search_track2_debounce_armed_ = true;
            }
        }
    });

    // Wire NavigationSidebarView callbacks
    nav_sidebar_->SetOnNavigate([this](const std::wstring& path, SidebarOpenDisposition disp) {
        HandleNavigationRequest(path, disp);
    });
    nav_sidebar_->SetOnBeforeEjectDrive([this](wchar_t drive_letter) {
        if (tab_bar_ && tab_bar_->EvacuateTabsOnDrive(drive_letter)) {
            enumerator_.StopWatchingAndCancel();
        }
    });

    // Wire FileListViewport callbacks
    file_list_viewport_->SetOnNavigateFolder(
        [this](const std::wstring& path, SidebarOpenDisposition disp) {
            if (disp == SidebarOpenDisposition::CurrentTab &&
                host_ctx_.configCenter != nullptr &&
                host_ctx_.configCenter->GetConfig().file_manager.open_folder_in_new_window) {
                disp = SidebarOpenDisposition::NewWindow;
            }
            HandleNavigationRequest(path, disp);
        });

    file_list_viewport_->SetOnMountDiskImage(
        [this](const std::wstring& image_path, SidebarOpenDisposition disp) {
            MountDiskImageAsync(image_path, disp);
        });

    file_list_viewport_->SetOnSelectionSummaryChanged(
        [this](const ViewportSelectionSummary& sum) {
            UpdateStatusBarSummary(sum);
            if (on_preview_target_changed_) {
                on_preview_target_changed_(sum.single_selected_path, preview_pane_open_);
            }
        });

    file_list_viewport_->SetOnSortChanged(
        [this](shell_view::ShellSortField field, bool asc) {
            ApplyFolderSortOrder(field, asc);
        });

    file_list_viewport_->SetOnViewModeChanged([this](FileExplorerViewMode new_mode) {
        const bool details = (new_mode == FileExplorerViewMode::Details);
        if (btn_status_details_view_) btn_status_details_view_->SetChecked(details);
        if (btn_status_grid_view_) btn_status_grid_view_->SetChecked(!details);
        SyncCommandBarState();
    });

    file_list_viewport_->SetChromeVisibilityHooks(
        [this]() { return show_command_bar_; },
        [this]() { return show_nav_pane_; },
        [this](bool show) { SetShowCommandBar(show); },
        [this](bool show) { SetShowNavPane(show); });

    file_list_viewport_->SetOnRefreshRequested([this]() { RefreshActiveView(); });
    file_list_viewport_->SetOnOutboundDragCompleted([this](DWORD) {
        if (tab_bar_) {
            tab_bar_->InvalidateInactiveTabSnapshots();
        }
    });

    // Wire ExplorerCommandBar callbacks
    command_bar_->SetNewMenuItemsBuilder([this]() -> std::vector<ui::PopupMenuItem> {
        if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
            return file_list_viewport_->BuildNewItemMenuItems();
        }
        return {};
    });
    command_bar_->SetOnNewItemRequested([this](ExplorerNewItemKind kind) {
        if (!file_list_viewport_ || !file_list_viewport_->IsVisible()) {
            return;
        }
        const bool en = (I18n::GetLanguage() == Language::EnUS);
        switch (kind) {
            case ExplorerNewItemKind::Folder:
                file_list_viewport_->CreateNewFolderInCurrentDirectory();
                break;
            case ExplorerNewItemKind::TextDocument:
                file_list_viewport_->CreateNewFileInCurrentDirectory(
                    en ? L"New Text Document.txt" : ZhUiC(L"新建文本文档.txt"));
                break;
            case ExplorerNewItemKind::MarkdownDocument:
                file_list_viewport_->CreateNewFileInCurrentDirectory(
                    en ? L"New Document.md" : ZhUiC(L"新建文档.md"));
                break;
            case ExplorerNewItemKind::Shortcut:
                file_list_viewport_->LaunchNewShortcutWizardInCurrentDirectory();
                break;
        }
    });
    command_bar_->SetOnCutClicked([this]() {
        if (command_bar_ && command_bar_->GetState().location_kind == ExplorerLocationKind::RecycleBin) {
            if (custom_cmd_adapter_.on_recycle_cut) {
                custom_cmd_adapter_.on_recycle_cut();
            }
        } else if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
            file_list_viewport_->CopySelectedToClipboard(true);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnCopyClicked([this]() {
        if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
            file_list_viewport_->CopySelectedToClipboard(false);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnPasteClicked([this]() {
        if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
            file_list_viewport_->PasteFromClipboardIntoCurrentDirectory();
        }
    });
    command_bar_->SetOnRenameClicked([this]() {
        if (custom_center_view_ && custom_center_view_->IsVisible() && on_custom_view_rename_) {
            (void)on_custom_view_rename_(custom_center_view_);
        } else if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
            (void)file_list_viewport_->BeginInlineRenameFocusedItem();
        }
    });
    command_bar_->SetOnDeleteClicked([this]() {
        if (command_bar_ && command_bar_->GetState().location_kind == ExplorerLocationKind::RecycleBin) {
            if (custom_cmd_adapter_.on_recycle_delete) {
                custom_cmd_adapter_.on_recycle_delete();
            }
        } else if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
            file_list_viewport_->DeleteSelectedItems(false);
        }
    });
    command_bar_->SetOnEmptyRecycleBinClicked([this]() {
        if (custom_cmd_adapter_.on_recycle_empty) {
            custom_cmd_adapter_.on_recycle_empty();
        }
    });
    command_bar_->SetOnRestoreRecycleBinClicked([this](bool selected_only) {
        if (custom_cmd_adapter_.on_recycle_restore) {
            custom_cmd_adapter_.on_recycle_restore(selected_only);
        }
    });
    command_bar_->SetOnEjectDriveClicked([this](wchar_t drive_letter) {
        if (drive_letter == 0) {
            return;
        }
        if (custom_cmd_adapter_.eject_drive) {
            custom_cmd_adapter_.eject_drive(drive_letter);
        } else if (nav_sidebar_) {
            nav_sidebar_->EjectRemovableDriveAsync(drive_letter);
        }
    });
    command_bar_->SetOnMountImageClicked([this](const std::wstring& image_path) {
        MountDiskImageAsync(image_path, SidebarOpenDisposition::CurrentTab);
    });
    command_bar_->SetOnFolderSortChanged([this](shell_view::ShellSortField field, bool asc) {
        ApplyFolderSortOrder(field, asc);
    });
    command_bar_->SetOnFolderSortRelevance([this]() {
        ApplySearchRelevanceOrder();
    });
    command_bar_->SetOnSearchQueryModified([this](std::wstring next_query) {
        CancelSearchTrack2DebounceTimer();
        auto* active = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
        if (active == nullptr) {
            return;
        }
        active->search_query = next_query;
        if (address_bar_) {
            address_bar_->SetSearchQueryText(next_query, false);
        }
        if (on_search_dispatched_) {
            on_search_dispatched_(active->current_path, next_query, true, false);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnCloseSearchClicked([this]() {
        CancelSearchTrack2DebounceTimer();
        auto* active = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
        if (active == nullptr) {
            return;
        }
        active->search_query.clear();
        if (address_bar_) {
            address_bar_->SetSearchQueryText(L"", false);
        }
        if (on_search_dispatched_) {
            on_search_dispatched_(active->current_path, L"", false, false);
        }
        if (custom_center_view_ && custom_center_view_->IsVisible()) {
            custom_center_view_->RequestFocus(false);
        } else if (file_list_viewport_) {
            file_list_viewport_->RequestFocus(false);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnRecycleSortChanged([this](RecycleBinSortColumn col, bool asc) {
        if (custom_cmd_adapter_.set_recycle_sort) {
            custom_cmd_adapter_.set_recycle_sort(col, asc);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnViewModeChanged([this](FileExplorerViewMode mode) {
        if (file_list_viewport_) {
            file_list_viewport_->SetViewMode(mode, true);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnToggleItemCheckboxes([this](bool enabled) {
        if (host_ctx_.configCenter != nullptr) {
            (void)host_ctx_.configCenter->UpdateShowItemCheckboxes(enabled);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnToggleFileExtensions([this](bool enabled) {
        if (host_ctx_.configCenter != nullptr) {
            const auto cur = host_ctx_.configCenter->GetConfig().file_manager;
            (void)host_ctx_.configCenter->UpdateShellViewOptions(
                enabled, cur.show_hidden_files, cur.show_super_hidden_files);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnToggleHiddenFiles([this](bool enabled) {
        if (host_ctx_.configCenter != nullptr) {
            const auto cur = host_ctx_.configCenter->GetConfig().file_manager;
            (void)host_ctx_.configCenter->UpdateShellViewOptions(
                cur.show_file_extensions, enabled, cur.show_super_hidden_files);
        }
        SyncCommandBarState();
    });
    command_bar_->SetOnTogglePreviewPane([this](bool enabled) {
        SetPreviewPaneOpen(enabled);
    });
    command_bar_->SetOnToggleCommandBar([this](bool enabled) {
        SetShowCommandBar(enabled);
    });
    command_bar_->SetOnToggleNavPane([this](bool enabled) {
        SetShowNavPane(enabled);
    });
    command_bar_->SetOnToggleThisPcQuickAccess([this](bool enabled) {
        SetShowThisPcQuickAccess(enabled);
    });
    command_bar_->SetNavPaneDisplayMenuItemsBuilder([this]() {
        return NavigationSidebarView::BuildNavPaneDisplayMenuItems(
            state_store_,
            [this]() {
                if (nav_sidebar_) {
                    nav_sidebar_->RebuildForCloudVisibilityChange();
                }
                if (on_cloud_nav_visibility_changed_) {
                    on_cloud_nav_visibility_changed_();
                }
            });
    });
    command_bar_->SetThisPcDisplayMenuItemsBuilder([this]() {
        return ThisPcDrivesView::BuildThisPcDisplayMenuItems(
            state_store_,
            [this](bool show) { SetShowThisPcQuickAccess(show); },
            [this]() {
                if (on_this_pc_drive_visibility_changed_) {
                    on_this_pc_drive_visibility_changed_();
                } else if (nav_sidebar_) {
                    nav_sidebar_->RebuildForCloudVisibilityChange();
                }
            });
    });
    command_bar_->SetOnEscapeToContent([this]() {
        FocusActiveCenterView(true);
    });
    command_bar_->SetMoreMenuItemsBuilder([this]() -> std::vector<ui::PopupMenuItem> {
        std::vector<ui::PopupMenuItem> items;
        if (!command_bar_) {
            return items;
        }
        const bool en = (I18n::GetLanguage() == Language::EnUS);
        const ExplorerCommandBarState& st = command_bar_->GetState();

        auto push_sep_if_needed = [&items]() {
            if (!items.empty() && !items.back().is_separator) {
                items.push_back(ui::PopupMenuItem::Separator());
            }
        };

        auto make_format_item = [this, en](wchar_t drv) {
            ui::PopupMenuItem fmt_it{};
            fmt_it.label = en
                ? (std::wstring(L"Format (") + drv + L":)...")
                : (std::wstring(ZhUiC(L"格式化 (")) + drv + L":)...");
            fmt_it.icon = FluentIconGlyph::HardDrive;
            fmt_it.on_invoke = [this, drv]() {
                if (custom_cmd_adapter_.on_before_format_drive) {
                    custom_cmd_adapter_.on_before_format_drive(drv);
                }
                shell_view::NativeContextMenuHost::InvokeFormatDriveDialog(
                    host_ctx_.threadPool, GetHwnd(), drv);
            };
            return fmt_it;
        };

        if (st.location_kind == ExplorerLocationKind::RecycleBin) {
            {
                ui::PopupMenuItem sel_all{};
                sel_all.label = en ? L"Select all" : ZhUiC(L"全选");
                sel_all.shortcut_hint = L"Ctrl+A";
                sel_all.is_enabled = (st.total_items > 0);
                sel_all.on_invoke = [this]() {
                    if (custom_cmd_adapter_.on_recycle_select_all) {
                        custom_cmd_adapter_.on_recycle_select_all();
                    }
                };
                items.push_back(std::move(sel_all));
            }
            {
                ui::PopupMenuItem sel_none{};
                sel_none.label = en ? L"Select none" : ZhUiC(L"取消选择");
                sel_none.is_enabled = (st.selected_count > 0);
                sel_none.on_invoke = [this]() {
                    if (custom_cmd_adapter_.on_recycle_clear_selection) {
                        custom_cmd_adapter_.on_recycle_clear_selection();
                    }
                };
                items.push_back(std::move(sel_none));
            }
            {
                ui::PopupMenuItem sel_inv{};
                sel_inv.label = en ? L"Invert selection" : ZhUiC(L"反选");
                sel_inv.is_enabled = (st.total_items > 0);
                sel_inv.on_invoke = [this]() {
                    if (custom_cmd_adapter_.on_recycle_invert_selection) {
                        custom_cmd_adapter_.on_recycle_invert_selection();
                    }
                };
                items.push_back(std::move(sel_inv));
            }
            push_sep_if_needed();
            {
                ui::PopupMenuItem prop_it{};
                prop_it.label = en ? L"Properties" : ZhUiC(L"属性");
                prop_it.shortcut_hint = L"Alt+Enter";
                prop_it.icon = FluentIconGlyph::Properties;
                prop_it.on_invoke = [this]() { ShowPropertiesForActiveView(); };
                items.push_back(std::move(prop_it));
            }
            return items;
        }

        if (st.location_kind == ExplorerLocationKind::ThisPc) {
            if (shell_view::PortableDeviceManager::IsPortableDeviceRootPath(st.current_path)) {
                ui::PopupMenuItem ref_it{};
                ref_it.label = en ? L"Refresh" : ZhUiC(L"刷新");
                ref_it.shortcut_hint = L"F5";
                ref_it.icon = FluentIconGlyph::Refresh;
                ref_it.on_invoke = [this]() { RefreshActiveView(); };
                items.push_back(std::move(ref_it));
                return items;
            }
            const bool is_unc_host = shell_view::IsUncHostRootPath(st.current_path);
            if (is_unc_host) {
                std::vector<std::wstring> selected_paths;
                if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                    selected_paths = file_list_viewport_->GetSelectedPaths();
                }

                shell_view::PinnedItemsManager* pinned_mgr =
                    host_ctx_.contextMenuHost ? host_ctx_.contextMenuHost->GetPinnedManager()
                                              : nullptr;
                if (pinned_mgr != nullptr) {
                    std::wstring pin_target_dir;
                    if (selected_paths.size() == 1) {
                        const std::wstring clean_sel =
                            os::FileSystemUtils::StripExtendedLengthPrefix(selected_paths[0]);
                        if (std::wstring canonical_share;
                            shell_view::TryParseUncShareRootPath(
                                clean_sel, nullptr, nullptr, &canonical_share)) {
                            pin_target_dir = std::move(canonical_share);
                        } else if (shell_view::IsUncHostRootPath(clean_sel)) {
                            pin_target_dir = shell_view::CanonicalizeUncHostRootPath(clean_sel);
                        }
                    } else if (st.selected_count == 0) {
                        pin_target_dir = shell_view::CanonicalizeUncHostRootPath(st.current_path);
                    }

                    if (!pin_target_dir.empty()) {
                        const bool in_qa = pinned_mgr->IsPinned(
                            events::PinTargetArea::QuickAccess, pin_target_dir);
                        ui::PopupMenuItem qa_it{};
                        qa_it.label = in_qa
                            ? (en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                            : (en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
                        qa_it.icon = in_qa ? FluentIconGlyph::Unpin : FluentIconGlyph::Pin;
                        qa_it.on_invoke = [pinned_mgr, pin_target_dir]() {
                            (void)pinned_mgr->TogglePinItem(
                                events::PinTargetArea::QuickAccess, pin_target_dir);
                        };
                        items.push_back(std::move(qa_it));
                    }
                }

                {
                    ui::PopupMenuItem copy_path{};
                    copy_path.label = en ? L"Copy as path" : ZhUiC(L"复制路径");
                    copy_path.shortcut_hint = L"Ctrl+Shift+C";
                    copy_path.icon = FluentIconGlyph::ClipboardList;
                    copy_path.on_invoke = [this, has_sel = (st.selected_count > 0)]() {
                        if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                            if (has_sel) {
                                file_list_viewport_->CopySelectedPathsAsQuotedText();
                            } else {
                                file_list_viewport_->CopyCurrentFolderPathAsQuotedText();
                            }
                        }
                    };
                    items.push_back(std::move(copy_path));
                }

                push_sep_if_needed();
            } else {
                const wchar_t fmt_drv = custom_cmd_adapter_.get_selected_formattable_drive_letter
                    ? custom_cmd_adapter_.get_selected_formattable_drive_letter()
                    : 0;
                if (fmt_drv != 0) {
                    items.push_back(make_format_item(fmt_drv));
                    push_sep_if_needed();
                }
            }
            {
                ui::PopupMenuItem map_it{};
                map_it.label = en ? L"Map network drive..." : ZhUiC(L"映射网络驱动器...");
                map_it.icon = FluentIconGlyph::NetworkDrive;
                map_it.on_invoke = [pool = host_ctx_.threadPool, hwnd = GetHwnd()]() {
                    auto fn = [hwnd]() {
                        const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                        (void)::WNetConnectionDialog(valid_owner, RESOURCETYPE_DISK);
                    };
                    if (pool != nullptr && pool->IsRunning()) {
                        pool->SubmitSta(std::move(fn));
                    } else {
                        fn();
                    }
                };
                items.push_back(std::move(map_it));
            }
            {
                ui::PopupMenuItem disc_it{};
                disc_it.label = en ? L"Disconnect network drive..." : ZhUiC(L"断开网络驱动器...");
                disc_it.icon = FluentIconGlyph::NetworkDriveDisconnect;
                disc_it.on_invoke = [pool = host_ctx_.threadPool, hwnd = GetHwnd()]() {
                    auto fn = [hwnd]() {
                        const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                        (void)::WNetDisconnectDialog(valid_owner, RESOURCETYPE_DISK);
                    };
                    if (pool != nullptr && pool->IsRunning()) {
                        pool->SubmitSta(std::move(fn));
                    } else {
                        fn();
                    }
                };
                items.push_back(std::move(disc_it));
            }
            if (!is_unc_host) {
                push_sep_if_needed();
                {
                    ui::PopupMenuItem prop_it{};
                    prop_it.label = en ? L"Properties" : ZhUiC(L"属性");
                    prop_it.shortcut_hint = L"Alt+Enter";
                    prop_it.icon = FluentIconGlyph::Properties;
                    prop_it.on_invoke = [this]() { ShowPropertiesForActiveView(); };
                    items.push_back(std::move(prop_it));
                }
            }
            return items;
        }

        // NormalFolder / SearchResults
        {
            ui::PopupMenuItem sel_all{};
            sel_all.label = en ? L"Select all" : ZhUiC(L"全选");
            sel_all.shortcut_hint = L"Ctrl+A";
            sel_all.is_enabled = (st.total_items > 0);
            sel_all.on_invoke = [this]() {
                if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                    file_list_viewport_->SelectAll();
                }
            };
            items.push_back(std::move(sel_all));
        }
        {
            ui::PopupMenuItem sel_none{};
            sel_none.label = en ? L"Select none" : ZhUiC(L"取消选择");
            sel_none.is_enabled = (st.selected_count > 0);
            sel_none.on_invoke = [this]() {
                if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                    file_list_viewport_->ClearSelection();
                }
            };
            items.push_back(std::move(sel_none));
        }
        {
            ui::PopupMenuItem sel_inv{};
            sel_inv.label = en ? L"Invert selection" : ZhUiC(L"反选");
            sel_inv.is_enabled = (st.total_items > 0);
            sel_inv.on_invoke = [this]() {
                if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                    file_list_viewport_->InvertSelection();
                }
            };
            items.push_back(std::move(sel_inv));
        }

        const bool is_normal_physical =
            (st.location_kind == ExplorerLocationKind::NormalFolder) &&
            !st.is_zip_archive &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(st.current_path);
        const std::vector<std::wstring> selected_paths =
            (file_list_viewport_ && file_list_viewport_->IsVisible() && st.selected_count > 0)
                ? file_list_viewport_->GetSelectedPaths()
                : std::vector<std::wstring>{};

        // Archive operations (Win11 built-in ZIP/7z/TAR extract & compress)
        const auto cur_snap = file_list_viewport_ ? file_list_viewport_->GetSnapshot() : nullptr;
        const bool is_valid_zip_view =
            st.is_zip_archive &&
            (!cur_snap || cur_snap->status == EnumerationStatus::Ok || cur_snap->status == EnumerationStatus::Empty);
        if (is_valid_zip_view) {
            if (const auto zip_split = ZipArchiveReader::SplitZipVirtualPath(st.current_path)) {
                const std::wstring archive_path = zip_split->archive_path;
                const std::wstring parent_dir = std::filesystem::path(archive_path).parent_path().wstring();
                push_sep_if_needed();
                if (!selected_paths.empty() && !parent_dir.empty()) {
                    ui::PopupMenuItem ext_sel{};
                    ext_sel.label = en ? L"Extract selected" : ZhUiC(L"提取所选内容");
                    ext_sel.icon = FluentIconGlyph::ZipFolder;
                    ext_sel.on_invoke = [pool = host_ctx_.threadPool, selected_paths, parent_dir]() {
                        auto fn = [selected_paths, parent_dir]() {
                            for (const auto& vp : selected_paths) {
                                if (const auto sp = ZipArchiveReader::SplitZipVirtualPath(vp)) {
                                    (void)ZipArchiveReader::ExtractToDirectory(
                                        sp->archive_path, sp->inner_path, parent_dir, true);
                                }
                            }
                        };
                        if (pool != nullptr && pool->IsRunning()) {
                            pool->SubmitMta(std::move(fn));
                        } else {
                            std::thread(std::move(fn)).detach();
                        }
                    };
                    items.push_back(std::move(ext_sel));
                }
                if (auto ext_all = shell_view::NativeContextMenuHost::BuildExtractAllMenuItem(
                        archive_path, host_ctx_.threadPool)) {
                    items.push_back(std::move(*ext_all));
                }
            }
        } else if (!selected_paths.empty() &&
                   !shell_view::PortableDeviceManager::IsPortableDevicePath(st.current_path)) {
            std::vector<ui::PopupMenuItem> archive_items;
            if (selected_paths.size() == 1) {
                if (auto ext_all = shell_view::NativeContextMenuHost::BuildExtractAllMenuItem(
                        selected_paths[0], host_ctx_.threadPool)) {
                    archive_items.push_back(std::move(*ext_all));
                }
            }
            if (auto compress_sub = shell_view::NativeContextMenuHost::BuildCompressToSubmenuItem(
                    selected_paths, host_ctx_.threadPool)) {
                archive_items.push_back(std::move(*compress_sub));
            }
            if (!archive_items.empty()) {
                push_sep_if_needed();
                for (auto& it : archive_items) {
                    items.push_back(std::move(it));
                }
            }
        }

        std::wstring physical_dir;
        if (is_normal_physical) {
            physical_dir = os::FileSystemUtils::StripExtendedLengthPrefix(st.current_path);
            if (physical_dir == shell_view::kVirtualPathDesktop && host_ctx_.desktopModel != nullptr) {
                physical_dir = host_ctx_.desktopModel->GetPersonalDesktopPath().wstring();
            }
            if (physical_dir.starts_with(L"shell:") ||
                physical_dir.starts_with(L"::{") ||
                shell_view::IsLinuxWslRootPath(physical_dir) ||
                shell_view::IsUncHostRootPath(physical_dir)) {
                physical_dir.clear();
            }
        }

        // Quick actions group: Pin to Quick access / Copy as path / Open in Terminal
        {
            std::vector<ui::PopupMenuItem> action_items;

            shell_view::PinnedItemsManager* pinned_mgr =
                host_ctx_.contextMenuHost ? host_ctx_.contextMenuHost->GetPinnedManager() : nullptr;
            if (pinned_mgr != nullptr) {
                std::wstring pin_target_dir;
                if (selected_paths.size() == 1 && !st.is_zip_archive) {
                    const std::wstring clean_sel =
                        os::FileSystemUtils::StripExtendedLengthPrefix(selected_paths[0]);
                    if (shell_view::IsLinuxWslDistroRootPath(clean_sel)) {
                        pin_target_dir = shell_view::CanonicalizeLinuxWslPath(clean_sel);
                    } else if (shell_view::IsUncHostRootPath(clean_sel)) {
                        pin_target_dir = shell_view::CanonicalizeUncHostRootPath(clean_sel);
                    } else if (std::wstring canonical_share;
                               shell_view::TryParseUncShareRootPath(
                                   clean_sel, nullptr, nullptr, &canonical_share)) {
                        pin_target_dir = std::move(canonical_share);
                    } else if (!clean_sel.empty() && !clean_sel.starts_with(L"shell:") &&
                               !clean_sel.starts_with(L"::{") &&
                               !shell_view::PortableDeviceManager::IsPortableDevicePath(clean_sel) &&
                               !shell_view::IsLinuxWslRootPath(clean_sel)) {
                        const DWORD attrs = ::GetFileAttributesW(
                            os::FileSystemUtils::ToExtendedLengthPath(clean_sel).c_str());
                        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                            pin_target_dir = clean_sel;
                        }
                    }
                } else if (st.selected_count == 0 && !physical_dir.empty()) {
                    pin_target_dir = physical_dir;
                } else if (st.selected_count == 0 && shell_view::IsUncHostRootPath(st.current_path)) {
                    pin_target_dir = shell_view::CanonicalizeUncHostRootPath(st.current_path);
                }

                if (!pin_target_dir.empty()) {
                    const bool in_qa = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, pin_target_dir);
                    bool allow_pin = true;
                    wchar_t drv_letter = 0;
                    if (IsDriveRootPathLocal(pin_target_dir, &drv_letter)) {
                        const wchar_t root[4]{drv_letter, L':', L'\\', L'\0'};
                        const UINT dtype = ::GetDriveTypeW(root);
                        allow_pin = (dtype == DRIVE_FIXED || dtype == DRIVE_REMOTE);
                    }
                    if (allow_pin || in_qa) {
                        ui::PopupMenuItem qa_it{};
                        qa_it.label = in_qa
                            ? (en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                            : (en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
                        qa_it.icon = in_qa ? FluentIconGlyph::Unpin : FluentIconGlyph::Pin;
                        qa_it.on_invoke = [pinned_mgr, pin_target_dir]() {
                            (void)pinned_mgr->TogglePinItem(
                                events::PinTargetArea::QuickAccess, pin_target_dir);
                        };
                        action_items.push_back(std::move(qa_it));
                    }
                }
            }

            if (st.selected_count > 0 || is_normal_physical) {
                ui::PopupMenuItem copy_path{};
                copy_path.label = en ? L"Copy as path" : ZhUiC(L"复制路径");
                copy_path.shortcut_hint = L"Ctrl+Shift+C";
                copy_path.icon = FluentIconGlyph::ClipboardList;
                copy_path.on_invoke = [this, has_sel = (st.selected_count > 0)]() {
                    if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                        if (has_sel) {
                            file_list_viewport_->CopySelectedPathsAsQuotedText();
                        } else {
                            file_list_viewport_->CopyCurrentFolderPathAsQuotedText();
                        }
                    }
                };
                action_items.push_back(std::move(copy_path));
            }

            if (!physical_dir.empty()) {
                ui::PopupMenuItem term_it{};
                term_it.label = en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
                term_it.icon = FluentIconGlyph::Terminal;
                term_it.on_invoke = [dir = physical_dir]() {
                    shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(dir);
                };
                action_items.push_back(std::move(term_it));
            }

            if (!action_items.empty()) {
                push_sep_if_needed();
                for (auto& it : action_items) {
                    items.push_back(std::move(it));
                }
            }
        }

        if (!st.is_portable_device) {
            push_sep_if_needed();
            {
                ui::PopupMenuItem prop_it{};
                prop_it.label = en ? L"Properties" : ZhUiC(L"属性");
                prop_it.shortcut_hint = L"Alt+Enter";
                prop_it.icon = FluentIconGlyph::Properties;
                prop_it.on_invoke = [this]() { ShowPropertiesForActiveView(); };
                items.push_back(std::move(prop_it));
            }
        }

        return items;
    });

    root_widget_->AddChild(tab_bar_);
    root_widget_->AddChild(address_bar_);
    root_widget_->AddChild(command_bar_);
    root_widget_->AddChild(nav_sidebar_);
    root_widget_->AddChild(file_list_viewport_);
    if (custom_center_view_) {
        root_widget_->AddChild(custom_center_view_);
    }
    if (preview_pane_widget_) {
        root_widget_->AddChild(preview_pane_widget_);
    }
    root_widget_->AddChild(btn_status_details_view_);
    root_widget_->AddChild(btn_status_grid_view_);
    root_widget_->AddChild(btn_status_preview_pane_);
    EnsureBreadcrumbOverlayTopmost();

    widget_host_.SetRootWidget(root_widget_);
    FocusActiveCenterView(false);
    SyncCommandBarState();
}

void FileExplorerWindow::EnsureBreadcrumbOverlayTopmost() {
    if (address_bar_ && root_widget_) {
        address_bar_->BindPopupOverlayContainer(nullptr);
        address_bar_->BindPopupOverlayContainer(root_widget_.get());
    }
}

bool FileExplorerWindow::IsPreviewEffectivelyVisible() const noexcept {
    // Auto-collapse right preview pane in Surface portrait / narrow split (< 640 DIP)
    return preview_pane_open_ && (GetClientSizeDip().width >= kAutoCollapsePreviewWindowWidthDip);
}

void FileExplorerWindow::ArrangeFiveZones() {
    if (!root_widget_) {
        return;
    }

    const SizeF win_dip = GetClientSizeDip();
    root_widget_->Arrange(RectF::FromXYWH(0.0f, 0.0f, win_dip.width, win_dip.height));

    // Zone 1: Top Tab Bar (40 DIP) + Address/Breadcrumb Bar (44 DIP) + Optional Command Bar (42 DIP)
    const float tab_h = TabBarController::kTabBarHeightDip;
    const float addr_h = AddressBreadcrumbBar::kBarHeightDip;
    const float cmd_h = (show_command_bar_ && command_bar_) ? ExplorerCommandBar::kBarHeightDip : 0.0f;
    if (tab_bar_) {
        tab_bar_->Arrange(RectF::FromXYWH(0.0f, 0.0f, win_dip.width, tab_h));
    }
    if (address_bar_) {
        address_bar_->Arrange(RectF::FromXYWH(0.0f, tab_h, win_dip.width, addr_h));
    }
    if (command_bar_) {
        command_bar_->SetVisible(show_command_bar_);
        if (show_command_bar_) {
            command_bar_->Arrange(RectF::FromXYWH(0.0f, tab_h + addr_h, win_dip.width, cmd_h));
        } else {
            command_bar_->Arrange({});
        }
    }

    // Zone 5: Bottom Status Bar (28 DIP)
    const float body_top = tab_h + addr_h + cmd_h;
    const float status_top = (std::max)(body_top, win_dip.height - kStatusBarHeightDip);
    const float body_h = (std::max)(0.0f, status_top - body_top);
    status_bar_rect_dip_ = RectF::FromXYWH(0.0f, status_top, win_dip.width, kStatusBarHeightDip);

    constexpr float kSbBtnSize = 24.0f;
    const float sb_btn_y = status_top + (kStatusBarHeightDip - kSbBtnSize) * 0.5f;
    float sb_btn_x = win_dip.width - 8.0f - kSbBtnSize;
    if (btn_status_preview_pane_) {
        if (!show_command_bar_) {
            btn_status_preview_pane_->SetVisible(true);
            btn_status_preview_pane_->Arrange(RectF::FromXYWH(sb_btn_x, sb_btn_y, kSbBtnSize, kSbBtnSize));
            sb_btn_x -= (kSbBtnSize + 8.0f);
        } else {
            btn_status_preview_pane_->SetVisible(false);
            btn_status_preview_pane_->Arrange({});
        }
    }
    if (btn_status_grid_view_) {
        btn_status_grid_view_->Arrange(RectF::FromXYWH(sb_btn_x, sb_btn_y, kSbBtnSize, kSbBtnSize));
        sb_btn_x -= (kSbBtnSize + 4.0f);
    }
    if (btn_status_details_view_) {
        btn_status_details_view_->Arrange(RectF::FromXYWH(sb_btn_x, sb_btn_y, kSbBtnSize, kSbBtnSize));
    }

    // Zone 2: Left Flat Navigation Sidebar + 6 DIP Splitter (hidden when !show_nav_pane_)
    float left_w = 0.0f;
    if (show_nav_pane_ && nav_sidebar_) {
        left_w = std::clamp(
            nav_sidebar_width_dip_,
            FileManagerLayoutState::kMinNavSidebarWidthDip,
            (std::max)(FileManagerLayoutState::kMinNavSidebarWidthDip, win_dip.width - 240.0f));
        nav_sidebar_->SetVisible(true);
        nav_sidebar_->Arrange(RectF::FromXYWH(0.0f, body_top, left_w, body_h));
        left_splitter_rect_dip_ = RectF::FromXYWH(
            left_w - kSplitterHitWidthDip * 0.5f,
            body_top,
            kSplitterHitWidthDip,
            body_h);
    } else {
        if (nav_sidebar_) {
            nav_sidebar_->SetVisible(false);
            nav_sidebar_->Arrange({});
        }
        left_splitter_rect_dip_ = {};
        if (active_splitter_drag_ == ActiveSplitterDrag::LeftNavSplitter) {
            active_splitter_drag_ = ActiveSplitterDrag::None;
        }
    }

    // Zone 4: Right On-Demand Preview Pane (Alt+P, auto-collapsed when width < 640 DIP)
    float right_w = 0.0f;
    const bool custom_view_active = (custom_center_view_ && custom_center_view_->IsVisible());
    const bool effective_preview_vis =
        preview_pane_open_ && !custom_view_active &&
        (win_dip.width >= kAutoCollapsePreviewWindowWidthDip);

    if (effective_preview_vis) {
        right_w = std::clamp(
            preview_pane_width_dip_,
            FileManagerLayoutState::kMinPreviewPaneWidthDip,
            (std::max)(FileManagerLayoutState::kMinPreviewPaneWidthDip, win_dip.width - left_w - 200.0f));
        const float preview_left = win_dip.width - right_w;
        preview_zone_rect_dip_ = RectF::FromXYWH(preview_left, body_top, right_w, body_h);
        right_splitter_rect_dip_ = RectF::FromXYWH(
            preview_left - kSplitterHitWidthDip * 0.5f,
            body_top,
            kSplitterHitWidthDip,
            body_h);
        if (preview_pane_widget_) {
            preview_pane_widget_->SetVisible(true);
            preview_pane_widget_->Arrange(preview_zone_rect_dip_);
        }
    } else {
        preview_zone_rect_dip_ = {};
        right_splitter_rect_dip_ = {};
        if (preview_pane_widget_) {
            preview_pane_widget_->SetVisible(false);
        }
    }

    // Sync native WS_CHILD preview host visibility & resource lifecycle when crossing 640 DIP or custom views!
    if (effective_preview_vis != last_effective_preview_visible_) {
        last_effective_preview_visible_ = effective_preview_vis;
        if (on_preview_target_changed_) {
            std::wstring sel_path;
            if (effective_preview_vis && file_list_viewport_) {
                const auto paths = file_list_viewport_->GetSelectedPaths();
                if (!paths.empty()) {
                    sel_path = paths.front();
                }
            }
            on_preview_target_changed_(sel_path, effective_preview_vis);
        }
    }

    // Zone 3: Center Main Viewport (FileListViewport or Part B Special View)
    const float center_w = (std::max)(0.0f, win_dip.width - left_w - right_w);
    center_zone_rect_dip_ = RectF::FromXYWH(left_w, body_top, center_w, body_h);

    if (custom_center_view_ && custom_center_view_->IsVisible()) {
        custom_center_view_->Arrange(center_zone_rect_dip_);
        if (file_list_viewport_) {
            file_list_viewport_->SetVisible(false);
        }
    } else if (file_list_viewport_) {
        file_list_viewport_->SetVisible(true);
        file_list_viewport_->Arrange(center_zone_rect_dip_);
    }
}

// ============================================================================
// Navigation, Tab Switching & Status Bar Formatting
// ============================================================================

void FileExplorerWindow::OnActiveTabSwitched(
    const ExplorerTabState& active_tab,
    bool restore_viewport_anchor) {
    LockProcessWorkingDirectoryToSystem32();
    CancelSearchTrack2DebounceTimer();
    search_sort_generation_.fetch_add(1, std::memory_order_acq_rel);
    active_search_in_progress_ = false;
    if (on_search_sort_override_changed_) {
        on_search_sort_override_changed_(std::nullopt);
    }
    if (file_list_viewport_) {
        file_list_viewport_->CancelSlowRenameTimer();
    }

    if (IsValid()) {
        ::SetWindowTextW(GetHwnd(), active_tab.title.c_str());
    }

    if (address_bar_) {
        address_bar_->SetCurrentPath(active_tab.current_path, active_tab.title);
        address_bar_->SetNavigationCapabilities(
            tab_bar_->CanGoBack(),
            tab_bar_->CanGoForward(),
            tab_bar_->CanGoUp());
        address_bar_->SetSearchQueryText(active_tab.search_query, false);
    }

    if (nav_sidebar_) {
        nav_sidebar_->SetActivePath(active_tab.current_path);
    }

    pending_directory_transition_ = false;
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdNavTransitionFallback);
    }

    // Check if Part B special view router (This PC / Recycle Bin) handles this path
    if (special_view_router_ && special_view_router_(this, active_tab.current_path)) {
        enumerator_.StopWatchingAndCancel();
        if (file_list_viewport_ && custom_center_view_ && custom_center_view_->IsVisible()) {
            file_list_viewport_->BindSnapshot(nullptr, false);
        }
        ArrangeFiveZones();
        SyncCommandBarState();
        RenderFrame();
        return;
    }

    if (restore_viewport_anchor && !pending_center_selection_) {
        pending_restore_anchor_ = true;
        pending_scroll_y_dip_ = active_tab.scroll_offset_y_dip;
        pending_select_paths_ = active_tab.selected_item_paths;
        pending_focused_path_ = active_tab.focused_item_path;
    }

    shell_view::ShellSortField sort_by = shell_view::ShellSortField::Name;
    bool sort_asc = true;
    if (state_store_ != nullptr) {
        const auto sort_pref = state_store_->GetSortOrderForFolder(active_tab.current_path);
        sort_by = sort_pref.sort_by;
        sort_asc = sort_pref.sort_ascending;
    }

    auto ensure_file_list_center_visible = [this]() {
        const ui::Widget* prev_focused = widget_host_.GetFocusedWidget();
        const bool prev_kb = widget_host_.IsFocusFromKeyboard();
        const bool should_focus_list =
            (prev_focused == nullptr) ||
            (prev_focused == custom_center_view_.get()) ||
            (prev_focused == file_list_viewport_.get());
        if (custom_center_view_) {
            custom_center_view_->SetVisible(false);
        }
        if (file_list_viewport_) {
            file_list_viewport_->SetVisible(true);
        }
        ArrangeFiveZones();
        if (should_focus_list) {
            FocusActiveCenterView(prev_kb);
        }
    };

    // If the tab already has a complete cached snapshot matching active_tab.current_path
    // (tab switch or "Move Tab to New Window"), bind immediately with 0 disk enumeration I/O,
    // unless a pending /select target is absent from the cached snapshot (e.g. newly downloaded file).
    if (active_tab.cached_snapshot &&
        !active_tab.cached_snapshot->is_partial_progressive &&
        !active_tab.cached_snapshot->is_search_result &&
        NormalizedFolderPathsEqual(active_tab.cached_snapshot->folder_path, active_tab.current_path) &&
        (!pending_center_selection_ ||
         pending_select_paths_.empty() ||
         SnapshotContainsAllTargetPaths(*active_tab.cached_snapshot, pending_select_paths_))) {
        ensure_file_list_center_visible();
        file_list_viewport_->BindSnapshot(
            active_tab.cached_snapshot,
            pending_restore_anchor_,
            pending_scroll_y_dip_,
            pending_select_paths_,
            pending_focused_path_,
            pending_center_selection_);
        const bool focus_after_center = pending_center_selection_;
        pending_restore_anchor_ = false;
        pending_scroll_y_dip_ = 0.0f;
        pending_select_paths_.clear();
        pending_focused_path_.clear();
        pending_center_selection_ = false;
        if (focus_after_center) {
            file_list_viewport_->RequestFocus();
        }

        enumerator_.AdoptCachedSnapshotAndWatch(active_tab.cached_snapshot);
        if (active_tab.cached_snapshot->sort_field != sort_by ||
            active_tab.cached_snapshot->sort_ascending != sort_asc) {
            enumerator_.ResortCurrentSnapshotAsync(sort_by, sort_asc);
        }
        if (HasNonWhitespace(active_tab.search_query) &&
            !IsSpecialVirtualViewPath(active_tab.current_path) &&
            on_search_dispatched_) {
            on_search_dispatched_(active_tab.current_path, active_tab.search_query, true, false);
        }
        RenderFrame();
        return;
    }

    // For virtual pages ("This PC" / "Recycle Bin") when Part B router is not yet installed,
    // clear file_list_viewport_ or enumerate physical directory.
    if (active_tab.current_path == shell_view::kVirtualPathThisPc ||
        active_tab.current_path == shell_view::kClsidThisPc ||
        active_tab.current_path == shell_view::kVirtualPathRecycleBin ||
        active_tab.current_path == shell_view::kClsidRecycleBin) {
        ensure_file_list_center_visible();
        enumerator_.StopWatchingAndCancel();
        auto empty_snap = std::make_shared<DirectorySnapshot>();
        empty_snap->folder_path = active_tab.current_path;
        empty_snap->status = EnumerationStatus::Empty;
        file_list_viewport_->BindSnapshot(empty_snap, false);
        RenderFrame();
        return;
    }

    // Flicker-free directory transition: keep current center view intact until the first
    // enumerated batch arrives (typically 0.5-3ms on local SSD), falling back to a clean
    // loading surface only if a slow network/disk directory takes longer than 45ms.
    if (!(custom_center_view_ && custom_center_view_->IsVisible())) {
        ensure_file_list_center_visible();
    } else {
        ArrangeFiveZones();
    }

    pending_directory_transition_ = true;
    if (IsValid()) {
        ::SetTimer(GetHwnd(), kTimerIdNavTransitionFallback, kNavTransitionFallbackMs, nullptr);
    }

    enumerator_.NavigateAndEnumerateAsync(
        active_tab.current_path,
        sort_by,
        sort_asc,
        GetHwnd());
    SyncCommandBarState();
}

void FileExplorerWindow::OnSearchSnapshotDelivered(
    std::shared_ptr<const DirectorySnapshot> search_snap,
    bool is_complete) {
    if (!search_snap) {
        if (is_complete && active_search_in_progress_) {
            active_search_in_progress_ = false;
            if (file_list_viewport_) {
                if (const auto cur = file_list_viewport_->GetSnapshot();
                    cur && cur->is_search_result && cur->search_in_progress && cur->entries.empty()) {
                    auto done_empty = std::make_shared<DirectorySnapshot>();
                    done_empty->generation_id = cur->generation_id + 1;
                    done_empty->folder_path = cur->folder_path;
                    done_empty->status = EnumerationStatus::Empty;
                    done_empty->is_search_result = true;
                    done_empty->search_in_progress = false;
                    done_empty->search_using_relevance_order = cur->search_using_relevance_order;
                    done_empty->sort_field = cur->sort_field;
                    done_empty->sort_ascending = cur->sort_ascending;
                    file_list_viewport_->BindSnapshot(std::move(done_empty), true);
                }
            }
            UpdateStatusBarSummary(latest_selection_summary_);
            RenderFrame();
        }
        return;
    }

    const bool preserve_anchor = search_snap->is_incremental_watcher_update;
    search_sort_generation_.fetch_add(1, std::memory_order_acq_rel);
    active_search_in_progress_ = search_snap->search_in_progress && !is_complete;
    SetCustomCenterViewWidget(nullptr);
    if (file_list_viewport_) {
        file_list_viewport_->BindSnapshot(std::move(search_snap), preserve_anchor);
    }
    UpdateStatusBarSummary(
        file_list_viewport_ ? file_list_viewport_->ComputeSelectionSummary()
                            : latest_selection_summary_);
    RenderFrame();
}

void FileExplorerWindow::ApplySearchRelevanceOrder() {
    search_sort_generation_.fetch_add(1, std::memory_order_acq_rel);
    if (on_search_sort_override_changed_) {
        on_search_sort_override_changed_(std::nullopt);
    }
    if (const auto* active_tab = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
        active_tab != nullptr && !active_tab->search_query.empty() && on_search_dispatched_) {
        on_search_dispatched_(active_tab->current_path, active_tab->search_query, true, true);
    }
}

void FileExplorerWindow::ApplyFolderSortOrder(shell_view::ShellSortField field, bool asc) {
    if (file_list_viewport_) {
        const auto cur_snap = file_list_viewport_->GetSnapshot();
        if (cur_snap && cur_snap->is_search_result) {
            if (on_search_sort_override_changed_) {
                on_search_sort_override_changed_(std::make_pair(field, asc));
            }
            auto next_snap = std::make_shared<DirectorySnapshot>();
            next_snap->generation_id = cur_snap->generation_id + 1;
            next_snap->folder_path = cur_snap->folder_path;
            next_snap->status = cur_snap->status;
            next_snap->win32_error_code = cur_snap->win32_error_code;
            next_snap->is_search_result = true;
            next_snap->search_in_progress = active_search_in_progress_;
            next_snap->search_results_truncated = cur_snap->search_results_truncated;
            next_snap->search_using_relevance_order = false;
            next_snap->is_downloads_root = cur_snap->is_downloads_root;
            next_snap->is_zip_archive_view = cur_snap->is_zip_archive_view;
            next_snap->is_portable_device_view = cur_snap->is_portable_device_view;
            next_snap->is_portable_device_root = cur_snap->is_portable_device_root;
            next_snap->is_read_only_volume = cur_snap->is_read_only_volume;
            next_snap->is_cloud_sync_scope = cur_snap->is_cloud_sync_scope;
            next_snap->cloud_sync_provider_name = cur_snap->cloud_sync_provider_name;
            next_snap->is_incremental_watcher_update = true;
            next_snap->backing_arena_owner =
                (cur_snap->string_arena.GetTotalAllocatedChars() > 0 ||
                 !cur_snap->backing_arena_owner)
                    ? cur_snap
                    : cur_snap->backing_arena_owner;
            next_snap->entries = cur_snap->entries;
            const bool folders_first =
                (field != shell_view::ShellSortField::DateAdded) &&
                !(cur_snap->is_downloads_root && field == shell_view::ShellSortField::DateModified);
            next_snap->sort_field = field;
            next_snap->sort_ascending = asc;

            constexpr size_t kAsyncSearchSortThreshold = 512u;
            if (next_snap->entries.size() > kAsyncSearchSortThreshold &&
                host_ctx_.threadPool != nullptr &&
                host_ctx_.threadPool->IsRunning() &&
                host_ctx_.eventBus != nullptr) {
                const uint64_t sort_gen =
                    search_sort_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
                const auto alive = alive_token_;
                host_ctx_.threadPool->SubmitMta(
                    [this, alive, sort_gen, next_snap, field, asc, folders_first]() {
                        if (!alive || !alive->load(std::memory_order_acquire) ||
                            search_sort_generation_.load(std::memory_order_acquire) != sort_gen) {
                            return;
                        }
                        DirectoryEnumerator::SortEntryIndices(
                            next_snap->entries, next_snap->sorted_indices, field, asc, folders_first);
                        if (!alive->load(std::memory_order_acquire) ||
                            search_sort_generation_.load(std::memory_order_acquire) != sort_gen) {
                            return;
                        }
                        host_ctx_.eventBus->PostCallbackToMainThread([this, alive, sort_gen, next_snap]() {
                            if (!alive || !alive->load(std::memory_order_acquire) ||
                                search_sort_generation_.load(std::memory_order_acquire) != sort_gen ||
                                !file_list_viewport_) {
                                return;
                            }
                            const auto live_snap = file_list_viewport_->GetSnapshot();
                            if (!live_snap || !live_snap->is_search_result) {
                                return;
                            }
                            file_list_viewport_->BindSnapshot(next_snap, true);
                            SyncCommandBarState();
                            RenderFrame();
                        });
                    });
            } else {
                search_sort_generation_.fetch_add(1, std::memory_order_acq_rel);
                DirectoryEnumerator::SortEntryIndices(
                    next_snap->entries, next_snap->sorted_indices, field, asc, folders_first);
                file_list_viewport_->BindSnapshot(next_snap, true);
                SyncCommandBarState();
                RenderFrame();
            }
            return;
        }
    }
    if (state_store_ != nullptr) {
        std::wstring active_path;
        if (const auto* active_tab = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
            active_tab != nullptr && !active_tab->current_path.empty()) {
            active_path = active_tab->current_path;
        } else if (file_list_viewport_) {
            if (const auto cur_snap = file_list_viewport_->GetSnapshot()) {
                active_path = cur_snap->folder_path;
            }
        }
        state_store_->SetSortOrderForFolder(active_path, field, asc);
    }
    enumerator_.ResortCurrentSnapshotAsync(field, asc);
    SyncCommandBarState();
}

void FileExplorerWindow::HandleNavigationRequest(
    const std::wstring& target_path,
    SidebarOpenDisposition disposition) {
    if (target_path.empty()) {
        return;
    }
    std::wstring resolved_path = target_path;
    if (shell_view::PinnedItemsManager* pinned_mgr =
            host_ctx_.contextMenuHost ? host_ctx_.contextMenuHost->GetPinnedManager() : nullptr) {
        resolved_path = pinned_mgr->ResolveQuickAccessTargetForOpen(resolved_path);
    }
    address_submit_token_.fetch_add(1, std::memory_order_acq_rel);
    if (disposition == SidebarOpenDisposition::NewWindow) {
        if (on_open_new_window_) {
            on_open_new_window_(resolved_path, std::nullopt);
            return;
        }
    }
    if (disposition == SidebarOpenDisposition::NewForegroundTab) {
        if (tab_bar_) {
            tab_bar_->AddNewTab(resolved_path, true);
            return;
        }
    }
    if (disposition == SidebarOpenDisposition::NewBackgroundTab) {
        if (tab_bar_) {
            tab_bar_->AddNewTab(resolved_path, false);
            return;
        }
    }
    if (tab_bar_) {
        tab_bar_->NavigateActiveTabTo(resolved_path);
    }
}

void FileExplorerWindow::HandleAddressBarSubmit(const std::wstring& target_path) {
    if (target_path.empty()) {
        return;
    }
    if (target_path.starts_with(L"shell:") || target_path.starts_with(L"::{")) {
        HandleNavigationRequest(target_path, SidebarOpenDisposition::CurrentTab);
        return;
    }

    const uint64_t token = address_submit_token_.fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto alive = alive_token_;
    core::EventBus* const ev_bus = host_ctx_.eventBus;
    shell_view::DesktopNamespaceModel* const desktop_model = host_ctx_.desktopModel;

    os::FolderViewSortField sort_field = os::FolderViewSortField::Name;
    bool sort_asc = true;
    if (const auto snap = file_list_viewport_ ? file_list_viewport_->GetSnapshot() : nullptr) {
        sort_asc = snap->sort_ascending;
        switch (snap->sort_field) {
            case shell_view::ShellSortField::Size:
                sort_field = os::FolderViewSortField::Size;
                break;
            case shell_view::ShellSortField::ItemType:
                sort_field = os::FolderViewSortField::ItemType;
                break;
            case shell_view::ShellSortField::DateModified:
                sort_field = os::FolderViewSortField::DateModified;
                break;
            case shell_view::ShellSortField::DateAdded:
                sort_field = os::FolderViewSortField::DateCreated;
                break;
            default:
                sort_field = os::FolderViewSortField::Name;
                break;
        }
    }

    auto post_navigate = [this, alive, ev_bus, token](std::wstring nav_path) {
        auto task = [this, alive, token, nav_path = std::move(nav_path)]() {
            if (!alive || !alive->load(std::memory_order_acquire) || is_closed_ ||
                address_submit_token_.load(std::memory_order_acquire) != token) {
                return;
            }
            HandleNavigationRequest(nav_path, SidebarOpenDisposition::CurrentTab);
        };
        if (ev_bus != nullptr && !ev_bus->IsMainThread()) {
            ev_bus->PostCallbackToMainThread(std::move(task));
        } else {
            task();
        }
    };

    auto post_open_virtual_or_shortcut = [this, alive, ev_bus, desktop_model](std::wstring sc_path) {
        auto task = [this, alive, desktop_model, sc_path = std::move(sc_path)]() {
            if (!alive || !alive->load(std::memory_order_acquire) || is_closed_) {
                return;
            }
            if (desktop_model != nullptr) {
                (void)desktop_model->OpenPathOrVirtualNode(sc_path, false);
            } else {
                os::LaunchRequest req{};
                req.target = sc_path;
                req.kind = os::LaunchTargetKind::Win32App;
                os::ProcessLauncher::LaunchAsync(std::move(req));
            }
        };
        if (ev_bus != nullptr && !ev_bus->IsMainThread()) {
            ev_bus->PostCallbackToMainThread(std::move(task));
        } else {
            task();
        }
    };

    auto is_virtual_nav_path = [](std::wstring_view p) noexcept -> bool {
        return p == shell_view::kVirtualPathThisPc ||
               p == shell_view::kClsidThisPc ||
               p == shell_view::kVirtualPathRecycleBin ||
               p == shell_view::kClsidRecycleBin ||
               p == shell_view::kVirtualPathDesktop ||
               p == shell_view::kVirtualPathNetwork ||
               p == shell_view::kClsidNetwork ||
               shell_view::IsLinuxWslRootPath(p) ||
               shell_view::IsUncHostRootPath(p);
    };

    if (shell_view::IsLinuxWslRootPath(target_path)) {
        post_navigate(std::wstring(shell_view::kVirtualPathLinux));
        return;
    }
    if (shell_view::IsUncHostRootPath(target_path)) {
        post_navigate(shell_view::CanonicalizeUncHostRootPath(target_path));
        return;
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(target_path)) {
        post_navigate(shell_view::PortableDeviceManager::CanonicalizePath(target_path));
        return;
    }

    auto work = [alive,
                 path = target_path,
                 sort_field,
                 sort_asc,
                 post_navigate = std::move(post_navigate),
                 post_open_virtual_or_shortcut = std::move(post_open_virtual_or_shortcut),
                 is_virtual_nav_path]() mutable {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }

        const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(path);
        const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());

        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                post_navigate(std::move(path));
                return;
            }

            // Existing regular file
            if (ZipArchiveReader::HasZipExtension(path) &&
                ZipArchiveReader::ShouldBrowseZipInLiteShell()) {
                post_navigate(std::move(path));
                return;
            }

            std::wstring lower_ext;
            const size_t dot = path.find_last_of(L'.');
            const size_t sep = path.find_last_of(L"\\/");
            if (dot != std::wstring::npos && (sep == std::wstring::npos || dot > sep)) {
                lower_ext = path.substr(dot);
                for (wchar_t& ch : lower_ext) {
                    ch = static_cast<wchar_t>(std::towlower(ch));
                }
            }

            if (lower_ext == L".url") {
                post_open_virtual_or_shortcut(std::move(path));
                return;
            }

            if (lower_ext == L".lnk") {
                shell_view::ParsedBinaryLnk parsed{};
                const bool parsed_ok =
                    shell_view::IconExtractionPipeline::ParseLnkBinaryInMemory(path, parsed);
                if (parsed_ok && parsed.target_is_remote) {
                    // Delegate remote .lnk to UI-thread MOTW confirmation flow.
                    post_open_virtual_or_shortcut(std::move(path));
                    return;
                }
                if (parsed_ok && !parsed.aumid.empty() && !parsed.run_as_admin) {
                    os::ProcessLauncher::LaunchUwpByAumidAsync(parsed.aumid, parsed.arguments);
                    return;
                }
                if (parsed_ok && parsed.arguments.empty() && !parsed.run_as_admin &&
                    !parsed.target_path.empty()) {
                    const std::wstring expanded_target =
                        os::ProcessLauncher::ExpandEnvStrings(parsed.target_path);
                    if (is_virtual_nav_path(expanded_target)) {
                        post_navigate(expanded_target);
                        return;
                    }
                    const std::wstring ext_target =
                        os::FileSystemUtils::ToExtendedLengthPath(expanded_target);
                    const DWORD target_attrs = ::GetFileAttributesW(ext_target.c_str());
                    if (target_attrs != INVALID_FILE_ATTRIBUTES) {
                        const bool target_is_dir = (target_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        const bool target_is_zip =
                            !target_is_dir &&
                            ZipArchiveReader::HasZipExtension(expanded_target) &&
                            ZipArchiveReader::ShouldBrowseZipInLiteShell();
                        if (target_is_dir || target_is_zip) {
                            post_navigate(
                                os::FileSystemUtils::StripExtendedLengthPrefix(expanded_target));
                            return;
                        }
                    }
                }
            }

            (void)::AllowSetForegroundWindow(ASFW_ANY);
            const uint64_t launch_token = os::ShellHooks::NotifyUserLaunchStarted();
            os::LaunchRequest req{};
            req.target = path;
            req.working_dir = std::filesystem::path(path).parent_path().wstring();
            req.kind = os::LaunchTargetKind::Win32App;
            req.folder_sort_field = sort_field;
            req.folder_sort_ascending = sort_asc;
            const auto res = os::ProcessLauncher::LaunchSync(req);
            if (res.IsOk()) {
                if (res.Value().process_id != 0 ||
                    !res.Value().resolved_exe_path.empty() ||
                    !res.Value().aumid.empty()) {
                    os::ShellHooks::UpdateUserLaunchPid(
                        launch_token,
                        res.Value().process_id,
                        res.Value().resolved_exe_path,
                        res.Value().aumid);
                }
            } else {
                os::ShellHooks::CancelUserLaunch(launch_token);
            }
            return;
        }

        // Virtual file path inside a .zip archive (e.g. C:\foo.zip\dir\readme.txt):
        // extract to temp and open directly instead of navigating as a folder.
        if (const auto zip_split = ZipArchiveReader::SplitZipVirtualPath(path);
            zip_split.has_value() && !zip_split->inner_path.empty()) {
            const std::wstring extracted = ZipArchiveReader::ExtractVirtualFileToTemp(
                zip_split->archive_path, zip_split->inner_path);
            if (!extracted.empty()) {
                (void)::AllowSetForegroundWindow(ASFW_ANY);
                const uint64_t launch_token = os::ShellHooks::NotifyUserLaunchStarted();
                os::LaunchRequest req{};
                req.target = extracted;
                req.working_dir = std::filesystem::path(extracted).parent_path().wstring();
                req.kind = os::LaunchTargetKind::Win32App;
                req.folder_sort_field = sort_field;
                req.folder_sort_ascending = sort_asc;
                const auto res = os::ProcessLauncher::LaunchSync(req);
                if (res.IsOk()) {
                    if (res.Value().process_id != 0 ||
                        !res.Value().resolved_exe_path.empty() ||
                        !res.Value().aumid.empty()) {
                        os::ShellHooks::UpdateUserLaunchPid(
                            launch_token,
                            res.Value().process_id,
                            res.Value().resolved_exe_path,
                            res.Value().aumid);
                    }
                } else {
                    os::ShellHooks::CancelUserLaunch(launch_token);
                }
                return;
            }
        }

        // Non-existent path, SMB path requiring auth, optical drive not ready,
        // invalid archive, or ZIP inner directory -> navigate so DirectoryEnumerator
        // handles authentication or presents the accurate error state.
        post_navigate(std::move(path));
    };

    if (host_ctx_.threadPool != nullptr && host_ctx_.threadPool->IsRunning()) {
        host_ctx_.threadPool->SubmitMta(std::move(work));
    } else {
        std::thread(std::move(work)).detach();
    }
}

void FileExplorerWindow::NavigateAndSelect(
    const std::wstring& folder_or_virtual_path,
    std::span<const std::wstring> select_item_paths,
    bool open_in_new_tab) {
    if (!tab_bar_) {
        return;
    }

    std::vector<std::wstring> sel_vec(select_item_paths.begin(), select_item_paths.end());
    const std::wstring norm_target = DirectoryEnumerator::NormalizeDirectoryPath(folder_or_virtual_path);
    const uint64_t target_hash = HashNormalizedPathFnv1a64(norm_target);

    // Check if any existing non-search tab is already at folder_or_virtual_path
    const auto& tabs = tab_bar_->GetTabs();
    for (size_t i = 0; i < tabs.size(); ++i) {
        if (HasNonWhitespace(tabs[i].search_query)) {
            continue;
        }
        const std::wstring norm_tab = DirectoryEnumerator::NormalizeDirectoryPath(tabs[i].current_path);
        if (HashNormalizedPathFnv1a64(norm_tab) == target_hash) {
            if (!sel_vec.empty()) {
                pending_restore_anchor_ = true;
                pending_select_paths_ = sel_vec;
                pending_focused_path_ = sel_vec.front();
                pending_center_selection_ = true;
            }
            tab_bar_->ActivateTabByIndex(i);

            // If tab_bar_ stayed on an already-active tab (ActivateTabByIndex was a no-op) or bound
            // a synchronous cached snapshot, apply centered highlight & keyboard focus immediately!
            // If the newly created/downloaded target is not in cur_snap yet, trigger an async refresh
            // while keeping pending_select_paths_ armed so it gets selected when the snapshot arrives.
            if (!sel_vec.empty() && file_list_viewport_) {
                const auto cur_snap = file_list_viewport_->GetSnapshot();
                if (cur_snap && !cur_snap->is_partial_progressive &&
                    NormalizedFolderPathsEqual(cur_snap->folder_path, folder_or_virtual_path)) {
                    if (SnapshotContainsAllTargetPaths(*cur_snap, sel_vec)) {
                        pending_restore_anchor_ = false;
                        pending_scroll_y_dip_ = 0.0f;
                        pending_select_paths_.clear();
                        pending_focused_path_.clear();
                        pending_center_selection_ = false;
                        file_list_viewport_->SelectAndScrollToPaths(sel_vec, true);
                        file_list_viewport_->RequestFocus();
                    } else {
                        enumerator_.RefreshCurrentDirectoryAsync(false);
                    }
                }
            }
            os::ShellHooks::ActivateWindowWithModalFallback(GetHwnd());
            RenderFrame();
            return;
        }
    }

    if (!sel_vec.empty()) {
        pending_restore_anchor_ = true;
        pending_select_paths_ = sel_vec;
        pending_focused_path_ = sel_vec.front();
        pending_center_selection_ = true;
    }

    if (open_in_new_tab && tab_bar_->GetTabCount() > 0) {
        tab_bar_->AddNewTab(folder_or_virtual_path, true);
    } else {
        tab_bar_->NavigateActiveTabTo(folder_or_virtual_path, std::move(sel_vec));
    }

    os::ShellHooks::ActivateWindowWithModalFallback(GetHwnd());
    RenderFrame();
}

void FileExplorerWindow::RefreshActiveView() {
    if (address_bar_) {
        address_bar_->RefreshLocalizedText();
    }
    if (command_bar_) {
        command_bar_->RefreshLocalizedText();
    }
    if (nav_sidebar_) {
        nav_sidebar_->RefreshSidebarEntries();
    }
    SyncCommandBarState();
    if (custom_center_view_ && custom_center_view_->IsVisible() && on_custom_view_refresh_) {
        if (on_custom_view_refresh_(custom_center_view_)) {
            return;
        }
    }
    if (const auto* active_tab = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
        active_tab != nullptr &&
        HasNonWhitespace(active_tab->search_query) &&
        IsThisPcVirtualPath(active_tab->current_path) &&
        on_search_dispatched_) {
        if (on_search_cache_invalidate_) {
            on_search_cache_invalidate_();
        }
        on_search_dispatched_(active_tab->current_path, active_tab->search_query, true, true);
        return;
    }
    if (host_ctx_.iconPipeline != nullptr && file_list_viewport_) {
        if (auto snap = file_list_viewport_->GetSnapshot()) {
            size_t invalidated_dirs = 0;
            const size_t total = snap->GetVisibleCount();
            for (size_t i = 0; i < total && invalidated_dirs < 512u; ++i) {
                const DirectoryEntry& entry = snap->GetSortedEntry(i);
                if (entry.is_directory && !entry.full_path.empty()) {
                    host_ctx_.iconPipeline->InvalidatePath(entry.full_path);
                    ++invalidated_dirs;
                }
            }
            if (auto* inner = file_list_viewport_->GetInnerViewport()) {
                const ui::VisibleIndexRange vis = inner->ComputeVisibleIndexRange();
                for (size_t i = vis.first_index; i < vis.end_index && i < total; ++i) {
                    const DirectoryEntry& entry = snap->GetSortedEntry(i);
                    if (!entry.is_directory && !entry.full_path.empty()) {
                        host_ctx_.iconPipeline->InvalidatePath(entry.full_path);
                    }
                }
            }
        }
    }
    enumerator_.RefreshCurrentDirectoryAsync(false);
}

void FileExplorerWindow::OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement) {
    ui::PopupMenuWindow::Shared().BindServicesFromHostIfUnset(&widget_host_);
    if (custom_center_view_ && custom_center_view_->IsVisible() && on_custom_view_actions_menu_) {
        if (on_custom_view_actions_menu_(custom_center_view_, placement)) {
            return;
        }
    }
    if (file_list_viewport_) {
        file_list_viewport_->OpenToolbarActionsMenu(placement);
    }
}

void FileExplorerWindow::ShowPropertiesForActiveView() {
    if (custom_center_view_ && custom_center_view_->IsVisible() && on_custom_view_properties_) {
        if (on_custom_view_properties_(custom_center_view_)) {
            return;
        }
    }
    if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
        file_list_viewport_->ShowPropertiesForSelectedOrFolder();
    }
}

void FileExplorerWindow::UpdateStatusBarSummary(const ViewportSelectionSummary& summary) {
    latest_selection_summary_ = summary;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const auto cur_snap = file_list_viewport_ ? file_list_viewport_->GetSnapshot() : nullptr;
    const bool is_search_view =
        (cur_snap && cur_snap->is_search_result) &&
        !(custom_center_view_ && custom_center_view_->IsVisible());
    const bool is_truncated = is_search_view && cur_snap->search_results_truncated;
    const bool is_searching = is_search_view && active_search_in_progress_ && !is_truncated;

    wchar_t buf[192]{};
    if (summary.selected_count == 0) {
        std::swprintf(
            buf,
            std::size(buf),
            is_truncated
                ? (is_en ? L"%zu+ items" : ZhUiC(L"%zu+ 个项目"))
                : (is_en ? L"%zu items" : ZhUiC(L"%zu 个项目")),
            summary.total_items);
    } else if (summary.selected_files_bytes > 0) {
        const std::wstring size_str =
            DirectoryEnumerator::FormatFileSizeForDisplay(summary.selected_files_bytes, false);
        std::swprintf(
            buf,
            std::size(buf),
            is_truncated
                ? (is_en ? L"%zu+ items  |  %zu item(s) selected (%ls)"
                         : ZhUiC(L"%zu+ 个项目  |  已选择 %zu 个项目 (%ls)"))
                : (is_en ? L"%zu items  |  %zu item(s) selected (%ls)"
                         : ZhUiC(L"%zu 个项目  |  已选择 %zu 个项目 (%ls)")),
            summary.total_items,
            summary.selected_count,
            size_str.c_str());
    } else {
        std::swprintf(
            buf,
            std::size(buf),
            is_truncated
                ? (is_en ? L"%zu+ items  |  %zu item(s) selected"
                         : ZhUiC(L"%zu+ 个项目  |  已选择 %zu 个项目"))
                : (is_en ? L"%zu items  |  %zu item(s) selected"
                         : ZhUiC(L"%zu 个项目  |  已选择 %zu 个项目")),
            summary.total_items,
            summary.selected_count);
    }

    std::wstring next_status(buf);
    if (is_truncated) {
        next_status += is_en
            ? L"  ·  Results truncated (refine query)"
            : ZhUiC(L"  ·  结果已截断，请缩小范围");
    } else if (is_searching) {
        next_status += is_en
            ? L"  ·  Searching subfolders..."
            : ZhUiC(L"  ·  正在搜索子文件夹...");
    }

    if (status_bar_left_text_ != next_status) {
        status_bar_left_text_ = std::move(next_status);
        if (root_widget_) {
            root_widget_->InvalidateLocalRect(status_bar_rect_dip_);
        }
    }
    SyncCommandBarState();
}

void FileExplorerWindow::SetCustomCenterViewWidget(const ui::Widget::Ptr& custom_view) {
    const ui::Widget* prev_focused = widget_host_.GetFocusedWidget();
    const bool prev_kb = widget_host_.IsFocusFromKeyboard();
    const bool focus_was_in_center_or_null =
        (prev_focused == nullptr) ||
        (prev_focused == file_list_viewport_.get()) ||
        (prev_focused == custom_center_view_.get());

    if (custom_center_view_ == custom_view) {
        if (custom_center_view_ && !custom_center_view_->IsVisible()) {
            custom_center_view_->SetVisible(true);
            ArrangeFiveZones();
            if (focus_was_in_center_or_null) {
                FocusActiveCenterView(prev_kb);
            }
            widget_host_.InvalidateAll();
        }
        return;
    }
    if (custom_center_view_) {
        custom_center_view_->SetVisible(false);
        if (root_widget_) {
            root_widget_->RemoveChild(custom_center_view_);
        }
    }
    custom_center_view_ = custom_view;
    if (custom_center_view_) {
        if (file_list_viewport_) {
            file_list_viewport_->CancelPendingIconRequests();
        }
        custom_center_view_->SetVisible(true);
        if (root_widget_) {
            root_widget_->AddChild(custom_center_view_);
            EnsureBreadcrumbOverlayTopmost();
        }
    }
    ArrangeFiveZones();
    if (focus_was_in_center_or_null || widget_host_.GetFocusedWidget() == nullptr) {
        FocusActiveCenterView(prev_kb);
    }
    widget_host_.InvalidateAll();
}

void FileExplorerWindow::SetPreviewPaneWidget(const ui::Widget::Ptr& preview_widget) {
    if (preview_pane_widget_ == preview_widget) {
        return;
    }
    if (preview_pane_widget_ && root_widget_) {
        root_widget_->RemoveChild(preview_pane_widget_);
    }
    preview_pane_widget_ = preview_widget;
    if (preview_pane_widget_ && root_widget_) {
        root_widget_->AddChild(preview_pane_widget_);
        EnsureBreadcrumbOverlayTopmost();
    }
    ArrangeFiveZones();
    widget_host_.InvalidateAll();
}

void FileExplorerWindow::SetPreviewPaneOpen(bool open) {
    if (preview_pane_open_ == open) {
        return;
    }
    preview_pane_open_ = open;
    if (state_store_ != nullptr) {
        state_store_->SetPreviewPaneOpen(open);
    }
    if (address_bar_) {
        address_bar_->SetPreviewPaneOpen(open);
    }
    if (btn_status_preview_pane_) {
        btn_status_preview_pane_->SetChecked(open);
    }
    ArrangeFiveZones();
    widget_host_.InvalidateAll();

    if (on_preview_target_changed_ && file_list_viewport_) {
        const auto sum = file_list_viewport_->ComputeSelectionSummary();
        on_preview_target_changed_(sum.single_selected_path, preview_pane_open_);
    }
    SyncCommandBarState();
}

void FileExplorerWindow::SetShowCommandBar(bool show) {
    if (show_command_bar_ == show) {
        return;
    }
    show_command_bar_ = show;
    if (state_store_ != nullptr) {
        state_store_->SetShowCommandBar(show);
    }
    ArrangeFiveZones();
    SyncCommandBarState();
    widget_host_.InvalidateAll();
    RenderFrame();
}

void FileExplorerWindow::SetShowNavPane(bool show) {
    if (show_nav_pane_ == show) {
        return;
    }
    show_nav_pane_ = show;
    if (state_store_ != nullptr) {
        state_store_->SetShowNavPane(show);
    }
    ArrangeFiveZones();
    SyncCommandBarState();
    widget_host_.InvalidateAll();
    RenderFrame();
}

void FileExplorerWindow::SetShowThisPcQuickAccess(bool show, bool notify_listeners) {
    if (show_this_pc_quick_access_ == show) {
        return;
    }
    show_this_pc_quick_access_ = show;
    if (notify_listeners) {
        if (state_store_ != nullptr) {
            state_store_->SetShowThisPcQuickAccess(show);
        }
        if (on_show_this_pc_quick_access_changed_) {
            on_show_this_pc_quick_access_changed_(show);
        }
    }
    SyncCommandBarState();
    widget_host_.InvalidateAll();
    RenderFrame();
}

void FileExplorerWindow::RefreshNavSidebarCloudVisibility() {
    if (nav_sidebar_) {
        nav_sidebar_->RebuildForCloudVisibilityChange();
        widget_host_.InvalidateAll();
        RenderFrame();
    }
}

void FileExplorerWindow::SyncCommandBarState() {
    const auto* active_tab = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
    const std::wstring current_path = active_tab ? active_tab->current_path : std::wstring{};
    const auto snap = file_list_viewport_ ? file_list_viewport_->GetSnapshot() : nullptr;
    const bool is_search =
        (snap && snap->is_search_result) && !(custom_center_view_ && custom_center_view_->IsVisible());
    const bool is_zip =
        (snap && snap->is_zip_archive_view) && !(custom_center_view_ && custom_center_view_->IsVisible());
    const bool is_wpd =
        (snap && snap->is_portable_device_view) && !(custom_center_view_ && custom_center_view_->IsVisible());
    const ExplorerLocationKind loc =
        ExplorerCommandBar::ClassifyLocationPath(current_path, is_search);

    if (address_bar_) {
        const bool search_supported =
            (loc != ExplorerLocationKind::ThisPc) || IsThisPcVirtualPath(current_path);
        address_bar_->SetSearchControlsEnabled(search_supported);
    }

    const bool show_status_view_btns =
        (loc == ExplorerLocationKind::NormalFolder ||
         loc == ExplorerLocationKind::SearchResults);
    if (btn_status_details_view_ && btn_status_details_view_->IsVisible() != show_status_view_btns) {
        btn_status_details_view_->SetVisible(show_status_view_btns);
    }
    if (btn_status_grid_view_ && btn_status_grid_view_->IsVisible() != show_status_view_btns) {
        btn_status_grid_view_->SetVisible(show_status_view_btns);
    }

    ExplorerCommandBarState st{};
    const bool is_read_only =
        (loc == ExplorerLocationKind::NormalFolder && !is_zip &&
         ((snap && snap->is_read_only_volume) ||
          (!is_wpd && os::DriveStorageUtils::IsPathOnReadOnlyVolume(current_path))));
    st.location_kind = loc;
    st.current_path = current_path;
    st.total_items = latest_selection_summary_.total_items;
    st.selected_count = latest_selection_summary_.selected_count;
    st.recycle_bin_has_any_items =
        (loc == ExplorerLocationKind::RecycleBin && custom_cmd_adapter_.has_any_recycle_items)
            ? custom_cmd_adapter_.has_any_recycle_items()
            : (st.total_items > 0);
    st.is_zip_archive = is_zip;
    st.is_portable_device = is_wpd;
    st.is_read_only_volume = is_read_only;
    st.is_cloud_sync_scope = (snap && snap->is_cloud_sync_scope && !is_zip);
    st.show_command_bar = show_command_bar_;
    st.show_nav_pane = show_nav_pane_;
    st.show_this_pc_quick_access = show_this_pc_quick_access_;
    st.preview_pane_open = preview_pane_open_;

    if (host_ctx_.configCenter != nullptr) {
        const auto& fm_cfg = host_ctx_.configCenter->GetConfig().file_manager;
        st.show_item_checkboxes = fm_cfg.show_item_checkboxes;
        st.show_file_extensions = fm_cfg.show_file_extensions;
        st.show_hidden_files = fm_cfg.show_hidden_files;
    }

    if (file_list_viewport_) {
        st.view_mode = file_list_viewport_->GetViewMode();
    } else if (state_store_ != nullptr) {
        st.view_mode = state_store_->GetLayoutState().view_mode;
    }

    const bool is_recycle_search =
        (loc == ExplorerLocationKind::RecycleBin) &&
        (active_tab != nullptr) &&
        HasNonWhitespace(active_tab->search_query);
    st.is_search_active = is_search || is_recycle_search;
    st.search_query =
        (st.is_search_active && active_tab != nullptr) ? active_tab->search_query : std::wstring{};

    if (snap && !custom_center_view_) {
        st.sort_field = snap->sort_field;
        st.sort_ascending = snap->sort_ascending;
        st.search_using_relevance_order = is_search && snap->search_using_relevance_order;
    } else if (state_store_ != nullptr) {
        const auto sort_pref = state_store_->GetSortOrderForFolder(current_path);
        st.sort_field = sort_pref.sort_by;
        st.sort_ascending = sort_pref.sort_ascending;
    }

    if (loc == ExplorerLocationKind::RecycleBin) {
        st.can_rename = false;
        st.can_paste = false;
        if (custom_cmd_adapter_.get_recycle_sort) {
            const auto [rb_col, rb_asc] = custom_cmd_adapter_.get_recycle_sort();
            st.recycle_sort_column = rb_col;
            st.sort_ascending = rb_asc;
        }
        if (custom_cmd_adapter_.get_recycle_original_drives) {
            st.recycle_bin_original_drives = custom_cmd_adapter_.get_recycle_original_drives();
        }
    } else if (loc == ExplorerLocationKind::ThisPc) {
        st.can_paste = false;
        const bool custom_visible = (custom_center_view_ != nullptr && custom_center_view_->IsVisible());
        st.can_rename = (custom_visible && custom_cmd_adapter_.can_rename_custom_selection)
            ? custom_cmd_adapter_.can_rename_custom_selection()
            : false;
        st.ejectable_drive_letter = (custom_visible && custom_cmd_adapter_.get_selected_ejectable_drive_letter)
            ? custom_cmd_adapter_.get_selected_ejectable_drive_letter()
            : 0;
    } else {
        st.can_rename = (st.selected_count >= 1) && !is_zip && !is_read_only &&
                        (!is_wpd || st.selected_count == 1);
        st.can_paste = (loc == ExplorerLocationKind::NormalFolder) && !is_zip && !is_read_only &&
                       shell_view::FileOperationEngine::CanPasteFilesFromClipboard();
        if (!is_zip && !is_wpd &&
            st.selected_count == 1 &&
            !latest_selection_summary_.single_selected_is_directory &&
            !latest_selection_summary_.single_selected_path.empty() &&
            os::DriveStorageUtils::IsDiskImagePath(latest_selection_summary_.single_selected_path)) {
            st.mountable_image_path = latest_selection_summary_.single_selected_path;
        } else if (loc == ExplorerLocationKind::NormalFolder && !is_zip && st.selected_count == 0) {
            const wchar_t drv = os::DriveStorageUtils::TryExtractDriveLetter(current_path);
            if (drv >= L'A' && drv <= L'Z') {
                bool ejectable = false;
                if (custom_cmd_adapter_.is_drive_ejectable) {
                    ejectable = custom_cmd_adapter_.is_drive_ejectable(drv);
                } else {
                    ejectable = os::DriveStorageUtils::IsDriveEjectableCached(drv);
                }
                if (ejectable) {
                    st.ejectable_drive_letter = drv;
                }
            }
        }
    }

    last_clipboard_seq_ = ::GetClipboardSequenceNumber();

    if (command_bar_) {
        command_bar_->SyncState(st);
    }

    // Recycle Bin & removable-drive Eject actions live in the command bar when visible;
    // fall back to the address bar when the command bar is hidden.
    if (address_bar_) {
        if (!show_command_bar_ && loc == ExplorerLocationKind::RecycleBin) {
            address_bar_->SetRecycleBinActionsState(
                true, st.total_items > 0, st.selected_count > 0);
            address_bar_->SetEjectDriveActionState(0);
        } else {
            address_bar_->SetRecycleBinActionsState(false, false, false);
            address_bar_->SetEjectDriveActionState(
                !show_command_bar_ ? st.ejectable_drive_letter : 0);
        }
    }
}

void FileExplorerWindow::MountDiskImageAsync(
    const std::wstring& image_path,
    SidebarOpenDisposition disposition) {
    if (image_path.empty() || !os::DriveStorageUtils::IsDiskImagePath(image_path)) {
        return;
    }

    const HWND owner_hwnd = IsValid() ? GetHwnd() : nullptr;
    const auto alive = alive_token_;
    core::EventBus* const ev_bus = host_ctx_.eventBus;

    auto task = [this, alive, ev_bus, owner_hwnd, image_path, disposition]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }

        const os::DiskImageMountResult res =
            os::DriveStorageUtils::MountDiskImageSync(image_path, owner_hwnd);

        if (!alive->load(std::memory_order_acquire) || res.user_cancelled || ev_bus == nullptr) {
            return;
        }

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        if (res.succeeded) {
            if (!res.drive_letters.empty()) {
                const wchar_t drv = res.drive_letters.front();
                const std::wstring drive_root{drv, L':', L'\\'};
                ev_bus->PostCallbackToMainThread([this, alive, drive_root, disposition]() {
                    if (!alive || !alive->load(std::memory_order_acquire) || !IsValid()) {
                        return;
                    }
                    HandleNavigationRequest(drive_root, disposition);
                });
                if (res.mounted_read_only && !res.already_mounted &&
                    os::DriveStorageUtils::IsVhdImagePath(image_path)) {
                    events::ShowMiniOsdEvent osd{};
                    osd.kind = events::MiniOsdKind::ToastWarning;
                    osd.durationMs = 2600;
                    osd.messageText = is_en
                        ? (std::wstring(L"Mounted virtual disk as read-only (") + drv + L":)")
                        : (std::wstring(ZhUi(L"已以只读方式装载虚拟硬盘 (")) + drv + L":)");
                    ev_bus->PostToMainThread(std::move(osd));
                }
            } else if (res.has_no_drive_letter) {
                events::ShowMiniOsdEvent osd{};
                osd.kind = events::MiniOsdKind::ToastWarning;
                osd.durationMs = 3500;
                osd.messageText = is_en
                    ? L"Disc image mounted, but no drive letter was assigned"
                    : std::wstring(ZhUi(L"镜像已装载，但未分配盘符（可能未分区、未初始化或为非 Windows 文件系统）"));
                ev_bus->PostToMainThread(std::move(osd));
            }
        } else {
            events::ShowMiniOsdEvent osd{};
            osd.kind = events::MiniOsdKind::ToastError;
            osd.durationMs = 3500;
            osd.messageText = os::DriveStorageUtils::FormatDiskImageMountErrorMessage(
                res.last_error, is_en);
            ev_bus->PostToMainThread(std::move(osd));
        }
    };

    // Run on a dedicated worker thread instead of the single shared STA ThreadPool thread so
    // an open VHD/VHDX UAC prompt or helper wait never stalls file ops, previews, or shutdown.
    if (host_ctx_.threadPool != nullptr && !host_ctx_.threadPool->IsRunning()) {
        return;
    }
    try {
        std::thread(std::move(task)).detach();
    } catch (...) {
    }
}

void FileExplorerWindow::SetExternalTabMergePreview(
    std::optional<ExternalTabMergePreview> preview) {
    if (!tab_bar_) {
        return;
    }
    tab_bar_->SetExternalMergePreview(std::move(preview));
    if (IsValid() && surface_.HasDirtyRegion()) {
        RenderFrame();
    }
}

// ============================================================================
// Theme, Material & D2D Device Recovery
// ============================================================================

void FileExplorerWindow::ApplyThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }
    if (gdi_snapshot_frozen_ && blur_suppressed_by_occlusion_) {
        const bool is_dark =
            (host_ctx_.themeManager != nullptr)
                ? host_ctx_.themeManager->GetResolvedTheme().is_dark_mode
                : true;
        frozen_gdi_fallback_color_ = is_dark ? RGB(25, 25, 25) : RGB(255, 255, 255);
        if (IsVisible() && !::IsIconic(GetHwnd())) {
            gdi_snapshot_frozen_ = false;
            blur_suppressed_by_occlusion_ = false;
            ReleaseFrozenGdiSnapshot();
            (void)SetBlurSuppressedByOcclusion(true, false);
        }
        return;
    }
    const DWORD wtnca_flags =
        WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON | WTNCA_NOSYSMENU | WTNCA_NOMIRRORHELP;
    (void)::SetWindowThemeNonClientAttributes(GetHwnd(), wtnca_flags, WTNCA_VALIDBITS);
    if (host_ctx_.themeManager != nullptr) {
        const auto theme = host_ctx_.themeManager->GetResolvedTheme();
        const bool blur_theme_active =
            (theme.material_style == core::ShellMaterialStyle::Blur &&
             theme.system_transparency_enabled);
        if (blur_theme_active && blur_suppressed_by_occlusion_) {
            (void)SetDarkModeAttribute(theme.is_dark_mode);
            const os::WindowCornerMode corner_mode =
                (theme.corner_radius_dip > 0.5f)
                    ? os::WindowCornerMode::Round
                    : os::WindowCornerMode::DoNotRound;
            (void)SetCornerPreference(corner_mode);
            (void)ApplyBackdropMaterial(os::WindowBackdropMode::Opaque);
            backdrop_active_ = false;
        } else {
            backdrop_active_ = host_ctx_.themeManager->ApplyWindowMaterial(
                GetHwnd(),
                core::ShellSurfaceKind::FileManager,
                true);
        }
    } else {
        (void)SetDarkModeAttribute(true);
        (void)SetCornerPreference(os::WindowCornerMode::Round);
        if (blur_suppressed_by_occlusion_) {
            (void)ApplyBackdropMaterial(os::WindowBackdropMode::Opaque);
            backdrop_active_ = false;
        } else {
            backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        }
    }
    const bool use_opaque_surface = !IsGlassBackdropActive();
    widget_host_.SetForceOpaqueSurface(use_opaque_surface);
    surface_.SetOpaqueAlphaMode(use_opaque_surface);
    (void)::SetWindowThemeNonClientAttributes(GetHwnd(), wtnca_flags, WTNCA_VALIDBITS);
    widget_host_.InvalidateAll();
    if (IsVisible() && !::IsIconic(GetHwnd())) {
        RenderFrame();
    }
}

bool FileExplorerWindow::IsGlassBackdropActive() const noexcept {
    if (host_ctx_.themeManager != nullptr) {
        const auto theme = host_ctx_.themeManager->GetResolvedTheme();
        return core::ThemeManager::IsGlassStyleActive(theme, backdrop_active_);
    }
    return backdrop_active_;
}

void FileExplorerWindow::ReleaseFrozenGdiSnapshot() noexcept {
    if (frozen_gdi_bitmap_ != nullptr) {
        ::DeleteObject(frozen_gdi_bitmap_);
        frozen_gdi_bitmap_ = nullptr;
    }
    frozen_gdi_width_px_ = 0;
    frozen_gdi_height_px_ = 0;
}

void FileExplorerWindow::PaintFrozenGdiSnapshot(HDC hdc) const noexcept {
    if (hdc == nullptr || !IsValid()) {
        return;
    }
    RECT rc{};
    if (!::GetClientRect(GetHwnd(), &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
        return;
    }
    const int dst_w = rc.right - rc.left;
    const int dst_h = rc.bottom - rc.top;
    if (frozen_gdi_bitmap_ != nullptr && frozen_gdi_width_px_ > 0 && frozen_gdi_height_px_ > 0) {
        HDC mem_dc = ::CreateCompatibleDC(hdc);
        if (mem_dc != nullptr) {
            HGDIOBJ old_obj = ::SelectObject(mem_dc, frozen_gdi_bitmap_);
            if (frozen_gdi_width_px_ == dst_w && frozen_gdi_height_px_ == dst_h) {
                ::BitBlt(hdc, 0, 0, dst_w, dst_h, mem_dc, 0, 0, SRCCOPY);
            } else {
                ::SetStretchBltMode(hdc, HALFTONE);
                ::StretchBlt(
                    hdc, 0, 0, dst_w, dst_h,
                    mem_dc, 0, 0, frozen_gdi_width_px_, frozen_gdi_height_px_, SRCCOPY);
            }
            ::SelectObject(mem_dc, old_obj);
            ::DeleteDC(mem_dc);
            return;
        }
    }
    HBRUSH br = ::CreateSolidBrush(frozen_gdi_fallback_color_);
    if (br != nullptr) {
        ::FillRect(hdc, &rc, br);
        ::DeleteObject(br);
    }
}

void FileExplorerWindow::ClearGdiRedirectionBitmap() noexcept {
    if (!IsValid()) {
        return;
    }
    if (HDC hdc = ::GetDC(GetHwnd())) {
        RECT rc{};
        if (::GetClientRect(GetHwnd(), &rc) && rc.right > rc.left && rc.bottom > rc.top) {
            ::PatBlt(hdc, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, BLACKNESS);
        }
        ::ReleaseDC(GetHwnd(), hdc);
    }
}

bool FileExplorerWindow::SetBlurSuppressedByOcclusion(bool suppressed, bool trim_dxgi) {
    if (!IsValid()) {
        return false;
    }

    if (suppressed) {
        if (blur_suppressed_by_occlusion_ && gdi_snapshot_frozen_) {
            return false;
        }

        const bool is_dark =
            (host_ctx_.themeManager != nullptr)
                ? host_ctx_.themeManager->GetResolvedTheme().is_dark_mode
                : true;
        frozen_gdi_fallback_color_ = is_dark ? RGB(25, 25, 25) : RGB(255, 255, 255);
        blur_suppressed_by_occlusion_ = true;
        backdrop_active_ = false;
        widget_host_.SetForceOpaqueSurface(true);

        const DWORD wtnca_flags =
            WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON | WTNCA_NOSYSMENU | WTNCA_NOMIRRORHELP;

        if (IsVisible() && !::IsIconic(GetHwnd())) {
            // Render an opaque D2D frame and capture its exact 1:1 BGRA backbuffer right
            // before Present(), then blit it into the native Win32 GDI redirection surface
            // and detach IDCompositionTarget + DXGI SwapChain. This eliminates both DWM
            // live blur chains and Win11 per-window DComp+DWMWCP_ROUND offscreen layers.
            std::vector<uint8_t> bgra;
            uint32_t cap_w = 0;
            uint32_t cap_h = 0;
            core::SwapChainSurface::PendingRawBgraCapture cap_req{};
            cap_req.out_bgra = &bgra;
            cap_req.out_width = &cap_w;
            cap_req.out_height = &cap_h;

            if (surface_.IsValid() && !surface_.IsSuspended()) {
                gdi_snapshot_frozen_ = false;
                surface_.ArmOneShotRawCapture(&cap_req);
                widget_host_.InvalidateAll();
                RenderFrame();
                surface_.ArmOneShotRawCapture(nullptr);
            }

            ReleaseFrozenGdiSnapshot();
            if (cap_req.succeeded && cap_w > 0 && cap_h > 0 &&
                bgra.size() == static_cast<size_t>(cap_w) * static_cast<size_t>(cap_h) * 4u) {
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = static_cast<LONG>(cap_w);
                bmi.bmiHeader.biHeight = -static_cast<LONG>(cap_h);
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                void* dib_bits = nullptr;
                HBITMAP hbmp =
                    ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
                if (hbmp != nullptr && dib_bits != nullptr) {
                    std::memcpy(dib_bits, bgra.data(), bgra.size());
                    frozen_gdi_bitmap_ = hbmp;
                    frozen_gdi_width_px_ = static_cast<int32_t>(cap_w);
                    frozen_gdi_height_px_ = static_cast<int32_t>(cap_h);
                } else if (hbmp != nullptr) {
                    ::DeleteObject(hbmp);
                }
            }

            (void)::SetWindowThemeNonClientAttributes(GetHwnd(), wtnca_flags, WTNCA_VALIDBITS);
            (void)ApplyBackdropMaterial(os::WindowBackdropMode::Opaque, ColorRgba{}, false);
            (void)::SetWindowThemeNonClientAttributes(GetHwnd(), wtnca_flags, WTNCA_VALIDBITS);

            gdi_snapshot_frozen_ = true;
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
            ::UpdateWindow(GetHwnd());
        } else {
            gdi_snapshot_frozen_ = true;
            ReleaseFrozenGdiSnapshot();
            (void)::SetWindowThemeNonClientAttributes(GetHwnd(), wtnca_flags, WTNCA_VALIDBITS);
            (void)ApplyBackdropMaterial(os::WindowBackdropMode::Opaque, ColorRgba{}, false);
            (void)::SetWindowThemeNonClientAttributes(GetHwnd(), wtnca_flags, WTNCA_VALIDBITS);
        }

        const bool was_live = !surface_.IsSuspended();
        surface_.SuspendSurfaceResources(trim_dxgi);
        return was_live;
    }

    if (!blur_suppressed_by_occlusion_ && !gdi_snapshot_frozen_) {
        return false;
    }
    const bool was_frozen = gdi_snapshot_frozen_;
    blur_suppressed_by_occlusion_ = false;
    gdi_snapshot_frozen_ = false;
    dirty_while_frozen_ = false;
    ReleaseFrozenGdiSnapshot();
    ApplyThemeAndMaterial();
    if (was_frozen) {
        ClearGdiRedirectionBitmap();
    }
    return false;
}

void FileExplorerWindow::OnDeviceLostRecovered() {
    if (gdi_snapshot_frozen_) {
        return;
    }
    if (surface_.RecreateSurfaceResources()) {
        widget_host_.InvalidateAll();
        RenderFrame();
    }
}

// ============================================================================
// Win32 Message Handling, WM_NCHITTEST & Keyboard Accelerators
// ============================================================================

LRESULT FileExplorerWindow::PerformNcHitTest(POINT screen_pt) const noexcept {
    HWND hwnd = GetHwnd();
    if (hwnd == nullptr) {
        return HTCLIENT;
    }

    RECT win_rc{};
    ::GetWindowRect(hwnd, &win_rc);
    if (!::PtInRect(&win_rc, screen_pt)) {
        return HTNOWHERE;
    }

    const bool is_zoomed = (::IsZoomed(hwnd) != FALSE);
    if (!is_zoomed) {
        const int32_t side_border_px = DipToPx(6.0f);
        const int32_t right_body_border_px = DipToPx(4.0f);
        const int32_t top_border_px = DipToPx(4.0f);
        const bool top = (screen_pt.y < win_rc.top + top_border_px);
        const bool bottom = (screen_pt.y >= win_rc.bottom - side_border_px);
        const bool corner_y = (screen_pt.y < win_rc.top + side_border_px) || bottom;
        const bool left = (screen_pt.x < win_rc.left + side_border_px);
        const bool right =
            (screen_pt.x >= win_rc.right - (corner_y ? side_border_px : right_body_border_px));

        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
    }

    POINT client_pt = screen_pt;
    ::ScreenToClient(hwnd, &client_pt);
    const PointF win_dip{PxToDip(client_pt.x), PxToDip(client_pt.y)};

    if (tab_bar_ && win_dip.y < TabBarController::kTabBarHeightDip) {
        return tab_bar_->HitTestNonClientZone(win_dip);
    }
    return HTCLIENT;
}

void FileExplorerWindow::FocusActiveCenterView(bool from_keyboard) {
    ui::Widget* target = nullptr;
    if (custom_center_view_ && custom_center_view_->IsVisible() && custom_center_view_->IsFocusable()) {
        target = custom_center_view_.get();
    } else if (file_list_viewport_ && file_list_viewport_->IsVisible() && file_list_viewport_->IsFocusable()) {
        target = file_list_viewport_.get();
    }
    if (target != nullptr) {
        widget_host_.SetFocusedWidget(target, from_keyboard);
    }
}

void FileExplorerWindow::CycleMajorPaneFocus(bool forward) {
    std::vector<ui::Widget*> panes;
    if (tab_bar_ && tab_bar_->IsVisible() && tab_bar_->IsFocusable()) {
        panes.push_back(tab_bar_.get());
    }
    if (address_bar_ && address_bar_->IsVisible() && address_bar_->IsFocusable()) {
        panes.push_back(address_bar_.get());
    }
    if (command_bar_ && command_bar_->IsVisible() && command_bar_->IsFocusable()) {
        panes.push_back(command_bar_.get());
    }
    if (nav_sidebar_ && nav_sidebar_->IsVisible() && nav_sidebar_->IsFocusable()) {
        panes.push_back(nav_sidebar_.get());
    }
    ui::Widget* center = nullptr;
    if (custom_center_view_ && custom_center_view_->IsVisible() && custom_center_view_->IsFocusable()) {
        center = custom_center_view_.get();
    } else if (file_list_viewport_ && file_list_viewport_->IsVisible() && file_list_viewport_->IsFocusable()) {
        center = file_list_viewport_.get();
    }
    if (center != nullptr) {
        panes.push_back(center);
    }
    if (panes.empty()) {
        return;
    }

    ui::Widget* focused = widget_host_.GetFocusedWidget();
    int cur_idx = -1;
    for (size_t i = 0; i < panes.size(); ++i) {
        ui::Widget* w = focused;
        while (w != nullptr) {
            if (w == panes[i]) {
                cur_idx = static_cast<int>(i);
                break;
            }
            w = w->GetParent();
        }
        if (cur_idx >= 0) {
            break;
        }
    }

    size_t next_idx = 0;
    if (cur_idx < 0) {
        next_idx = forward ? 0 : (panes.size() - 1);
    } else {
        const size_t n = panes.size();
        next_idx = forward ? ((static_cast<size_t>(cur_idx) + 1) % n)
                           : ((static_cast<size_t>(cur_idx) + n - 1) % n);
    }

    ui::Widget* target = panes[next_idx];
    if (target == address_bar_.get() && address_bar_) {
        address_bar_->FocusBreadcrumbFromKeyboard();
    } else if (target == command_bar_.get() && command_bar_) {
        command_bar_->FocusFromKeyboard(false);
    } else {
        widget_host_.SetFocusedWidget(target, true);
    }
}

bool FileExplorerWindow::HandleWindowAcceleratorKey(uint32_t vk, ui::KeyModifiers mods) {
    const bool ctrl = ui::HasKeyModifier(mods, ui::KeyModifiers::Ctrl);
    const bool shift = ui::HasKeyModifier(mods, ui::KeyModifiers::Shift);
    const bool alt = ui::HasKeyModifier(mods, ui::KeyModifiers::Alt);
    const bool editing_text =
        (dynamic_cast<ui::InlineEditBox*>(widget_host_.GetFocusedWidget()) != nullptr) ||
        (address_bar_ != nullptr && address_bar_->IsInAddressEditMode());

    // F6 / Shift+F6: Standard Explorer major pane cycling (Tabs -> Address -> Command -> Nav -> Content)
    if (vk == VK_F6 && !ctrl && !alt) {
        if (address_bar_ && address_bar_->IsInAddressEditMode()) {
            address_bar_->ExitAddressEditMode(false, false);
        }
        CycleMajorPaneFocus(!shift);
        return true;
    }

    // Tab management & folder creation shortcuts
    if (ctrl && !alt) {
        if (vk >= '1' && vk <= '9' && !shift && tab_bar_) {
            const size_t tab_count = tab_bar_->GetTabCount();
            if (tab_count > 0) {
                const size_t target_idx = (vk == '9')
                    ? (tab_count - 1)
                    : static_cast<size_t>(vk - '1');
                if (target_idx < tab_count) {
                    (void)tab_bar_->ActivateTabByIndex(target_idx);
                    return true;
                }
            }
        }
        if (vk == 'T' && !shift) {
            if (tab_bar_) tab_bar_->AddNewTab(shell_view::kVirtualPathThisPc, true);
            return true;
        }
        if ((vk == 'W' || vk == VK_F4) && !shift) {
            if (tab_bar_) tab_bar_->CloseTabByIndex(tab_bar_->GetActiveTabIndex());
            return true;
        }
        if (vk == VK_TAB) {
            if (tab_bar_) tab_bar_->CycleNextTab(!shift);
            return true;
        }
        if (vk == 'N' && !shift) {
            if (on_open_new_window_) {
                const auto* active = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
                on_open_new_window_(
                    active ? active->current_path : std::wstring(shell_view::kVirtualPathThisPc),
                    std::nullopt);
            }
            return true;
        }
        if (vk == 'N' && shift && !editing_text) {
            if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                file_list_viewport_->CreateNewFolderInCurrentDirectory();
            }
            return true;
        }
        if (vk == 'L' && !shift) {
            if (address_bar_) address_bar_->EnterAddressEditMode();
            return true;
        }
        if (vk == 'F' && !shift) {
            if (address_bar_) address_bar_->FocusSearchBox();
            return true;
        }
        if (vk == 'R' && !shift) {
            RefreshActiveView();
            return true;
        }
        // Window-level Ctrl+Shift+E (extensions) & Ctrl+Shift+H (hidden items)
        if (shift && (vk == 'E' || vk == 'H') && host_ctx_.configCenter != nullptr) {
            const auto cfg = host_ctx_.configCenter->GetConfig().file_manager;
            const bool next_ext = (vk == 'E') ? !cfg.show_file_extensions : cfg.show_file_extensions;
            const bool next_hid = (vk == 'H') ? !cfg.show_hidden_files : cfg.show_hidden_files;
            (void)host_ctx_.configCenter->UpdateShellViewOptions(
                next_ext,
                next_hid,
                cfg.show_super_hidden_files);
            return true;
        }
    }

    // Navigation, Properties & Preview Pane shortcuts
    if (alt && !ctrl && !shift) {
        if (vk == VK_LEFT) {
            if (tab_bar_) (void)tab_bar_->GoBack();
            return true;
        }
        if (vk == VK_RIGHT) {
            if (tab_bar_) (void)tab_bar_->GoForward();
            return true;
        }
        if (vk == VK_UP) {
            if (tab_bar_) (void)tab_bar_->GoUp();
            return true;
        }
        if (vk == 'D') {
            if (address_bar_) address_bar_->EnterAddressEditMode();
            return true;
        }
        if (vk == 'P') {
            SetPreviewPaneOpen(!preview_pane_open_);
            return true;
        }
        if (vk == VK_RETURN && !editing_text) {
            if (widget_host_.GetFocusedWidget() == nav_sidebar_.get() && nav_sidebar_ &&
                nav_sidebar_->OpenPropertiesForActiveEntry()) {
                return true;
            }
            ShowPropertiesForActiveView();
            return true;
        }
        if (vk == VK_F4) {
            ::PostMessageW(GetHwnd(), WM_CLOSE, 0, 0);
            return true;
        }
    }

    if (!ctrl && !alt && !shift) {
        if (vk == VK_F2 && !editing_text &&
            widget_host_.GetFocusedWidget() != nav_sidebar_.get()) {
            if (custom_center_view_ && custom_center_view_->IsVisible() && on_custom_view_rename_) {
                if (on_custom_view_rename_(custom_center_view_)) {
                    return true;
                }
            } else if (file_list_viewport_ && file_list_viewport_->IsVisible()) {
                if (file_list_viewport_->BeginInlineRenameFocusedItem()) {
                    return true;
                }
            }
        }
        if (vk == VK_F4) {
            if (address_bar_) address_bar_->EnterAddressEditMode();
            return true;
        }
        if (vk == VK_F5) {
            RefreshActiveView();
            return true;
        }
        if (vk == VK_F3) {
            if (address_bar_) address_bar_->FocusSearchBox();
            return true;
        }
        // Backspace goes up one level when no text edit box has focus
        if (vk == VK_BACK) {
            if (!editing_text) {
                if (tab_bar_) (void)tab_bar_->GoUp();
                return true;
            }
        }
        if (vk == VK_ESCAPE) {
            if (tab_bar_ && tab_bar_->CancelActiveTabDrag()) {
                ::ReleaseCapture();
                return true;
            }
            if (nav_sidebar_ && nav_sidebar_->CancelActiveReorder()) {
                return true;
            }
            if (address_bar_ && address_bar_->IsSubfolderPopupOpen()) {
                address_bar_->DismissSubfolderPopup(true);
                return true;
            }
            if (address_bar_ && address_bar_->IsAutocompletePopupOpen()) {
                address_bar_->DismissAutocompletePopup(true);
                return true;
            }
            if (address_bar_ && address_bar_->IsInAddressEditMode()) {
                address_bar_->ExitAddressEditMode(false);
                return true;
            }
            if (!editing_text && widget_host_.GetFocusedWidget() == nav_sidebar_.get()) {
                FocusActiveCenterView(true);
                return true;
            }
        }
        // Pressing Space on a selected focused item in FileListViewport opens the preview pane
        if (vk == VK_SPACE && !preview_pane_open_) {
            if (widget_host_.GetFocusedWidget() == file_list_viewport_.get() &&
                file_list_viewport_ && file_list_viewport_->IsVisible() &&
                file_list_viewport_->IsFocusedItemSelected()) {
                SetPreviewPaneOpen(true);
                return true;
            }
        }
    }

    return false;
}

std::optional<LRESULT> FileExplorerWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    // 1. Forward owner-draw context menu messages to NativeContextMenuHost
    if (host_ctx_.contextMenuHost != nullptr) {
        if (auto menu_res = host_ctx_.contextMenuHost->HandleMenuMessage(GetHwnd(), msg, wparam, lparam)) {
            return menu_res;
        }
    }

    // Wake immediately from GDI snapshot freeze on any direct user interaction so clicks,
    // scrolls, drags, and keyboard shortcuts act on a live D2D/DComp surface with zero lag.
    if (gdi_snapshot_frozen_ &&
        (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN ||
         msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL ||
         msg == WM_NCLBUTTONDOWN || msg == WM_NCRBUTTONDOWN ||
         msg == WM_XBUTTONDOWN || msg == WM_NCXBUTTONDOWN ||
         msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)) {
        (void)SetBlurSuppressedByOcclusion(false);
        if (on_blur_budget_state_changed_) {
            on_blur_budget_state_changed_();
        }
    }

    switch (msg) {
        case WM_NCCALCSIZE: {
            if (wparam == FALSE) {
                return 0;
            }
            if (lparam != 0) {
                if (::IsZoomed(GetHwnd())) {
                    auto* ncp = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
                    const uint32_t dpi = GetDpi();
                    const int frame_x = ::GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) +
                                        ::GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    const int frame_y = ::GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) +
                                        ::GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    ncp->rgrc[0].left += frame_x;
                    ncp->rgrc[0].top += frame_y;
                    ncp->rgrc[0].right -= frame_x;
                    ncp->rgrc[0].bottom -= frame_y;

                    if (HMONITOR hmon = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST)) {
                        MONITORINFO mi{};
                        mi.cbSize = sizeof(mi);
                        if (::GetMonitorInfoW(hmon, &mi) != FALSE) {
                            ncp->rgrc[0].left = (std::max)(ncp->rgrc[0].left, mi.rcWork.left);
                            ncp->rgrc[0].top = (std::max)(ncp->rgrc[0].top, mi.rcWork.top);
                            ncp->rgrc[0].right = (std::min)(ncp->rgrc[0].right, mi.rcWork.right);
                            ncp->rgrc[0].bottom = (std::min)(ncp->rgrc[0].bottom, mi.rcWork.bottom);
                        }
                    }
                }
                return 0;
            }
            return 0;
        }

        case WM_NCACTIVATE: {
            // Pass lparam = -1 so Win32 never repaints a classic non-client caption bar on focus toggle.
            return ::DefWindowProcW(GetHwnd(), WM_NCACTIVATE, wparam, static_cast<LPARAM>(-1));
        }

        case WM_ERASEBKGND: {
            if (gdi_snapshot_frozen_) {
                return 1;
            }
            break;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wparam) != WA_INACTIVE) {
                if (gdi_snapshot_frozen_ || blur_suppressed_by_occlusion_) {
                    (void)SetBlurSuppressedByOcclusion(false);
                }
                if (command_bar_) {
                    last_clipboard_seq_ = ::GetClipboardSequenceNumber();
                    command_bar_->RefreshPasteCapability(
                        shell_view::FileOperationEngine::CanPasteFilesFromClipboard());
                    if (surface_.HasDirtyRegion()) {
                        RenderFrame();
                    }
                }
            }
            if (on_blur_budget_state_changed_) {
                on_blur_budget_state_changed_();
            }
            break;
        }

        case WM_KILLFOCUS: {
            ui::Widget* fw = widget_host_.GetFocusedWidget();
            if (fw != nullptr &&
                (fw == file_list_viewport_.get() ||
                 fw == custom_center_view_.get() ||
                 fw == nav_sidebar_.get())) {
                last_focused_before_deactivate_ = fw->weak_from_this();
            } else {
                last_focused_before_deactivate_.reset();
            }
            break;
        }

        case WM_SETFOCUS: {
            if (widget_host_.GetFocusedWidget() == nullptr) {
                if (auto prev = last_focused_before_deactivate_.lock();
                    prev && prev->GetHost() == &widget_host_ && prev->IsFocusable()) {
                    widget_host_.SetFocusedWidget(prev.get(), false);
                } else {
                    FocusActiveCenterView(false);
                }
            }
            last_focused_before_deactivate_.reset();
            break;
        }

        case WM_ENTERSIZEMOVE: {
            in_size_move_loop_ = true;
            if (gdi_snapshot_frozen_ || blur_suppressed_by_occlusion_) {
                (void)SetBlurSuppressedByOcclusion(false);
            }
            break;
        }

        case WM_EXITSIZEMOVE: {
            in_size_move_loop_ = false;
            if (on_blur_budget_state_changed_) {
                on_blur_budget_state_changed_();
            }
            break;
        }

        case WM_SHOWWINDOW: {
            if (on_blur_budget_state_changed_) {
                on_blur_budget_state_changed_();
            }
            break;
        }

        case WM_NCHITTEST: {
            const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            return PerformNcHitTest(pt);
        }

        case WM_NCMOUSEMOVE: {
            if (!tracking_nc_mouse_leave_ && GetHwnd() != nullptr) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE | TME_NONCLIENT;
                tme.hwndTrack = GetHwnd();
                if (::TrackMouseEvent(&tme) != FALSE) {
                    tracking_nc_mouse_leave_ = true;
                }
            }
            const bool over_max = (wparam == HTMAXBUTTON);
            if (!over_max) {
                nc_max_btn_pressed_ = false;
            }
            if (tab_bar_) {
                tab_bar_->SetMaximizeButtonNcState(over_max, over_max && nc_max_btn_pressed_);
                if (surface_.HasDirtyRegion()) {
                    RenderFrame();
                }
            }
            if (over_max) {
                return 0;
            }
            break;
        }

        case WM_NCMOUSELEAVE: {
            tracking_nc_mouse_leave_ = false;
            nc_max_btn_pressed_ = false;
            if (tab_bar_) {
                tab_bar_->SetMaximizeButtonNcState(false, false);
                if (surface_.HasDirtyRegion()) {
                    RenderFrame();
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (tab_bar_) {
                nc_max_btn_pressed_ = false;
                tab_bar_->SetMaximizeButtonNcState(false, false);
            }
            break;
        }

        case WM_NCLBUTTONDOWN:
        case WM_NCRBUTTONDOWN: {
            if (address_bar_ != nullptr && address_bar_->IsInAddressEditMode()) {
                address_bar_->ExitAddressEditMode(false);
                widget_host_.SetFocusedWidget(nullptr);
                RenderFrame();
            }
            if (msg == WM_NCLBUTTONDOWN && wparam == HTMAXBUTTON) {
                nc_max_btn_pressed_ = true;
                if (tab_bar_) {
                    tab_bar_->SetMaximizeButtonNcState(true, true);
                    RenderFrame();
                }
                return 0;
            }
            break;
        }

        case WM_NCLBUTTONUP: {
            if (wparam == HTMAXBUTTON) {
                nc_max_btn_pressed_ = false;
                if (tab_bar_) {
                    tab_bar_->SetMaximizeButtonNcState(true, false);
                }
                ::ShowWindow(GetHwnd(), ::IsZoomed(GetHwnd()) ? SW_RESTORE : SW_MAXIMIZE);
                return 0;
            }
            break;
        }

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
            if (mmi != nullptr) {
                mmi->ptMinTrackSize.x = DipToPx(560.0f);
                mmi->ptMinTrackSize.y = DipToPx(360.0f);
            }
            return 0;
        }

        case WM_SIZE: {
            const int32_t w_px = (std::max)(1, static_cast<int32_t>(LOWORD(lparam)));
            const int32_t h_px = (std::max)(1, static_cast<int32_t>(HIWORD(lparam)));
            const bool is_max = (wparam == SIZE_MAXIMIZED);
            if (address_bar_ && address_bar_->IsSubfolderPopupOpen()) {
                address_bar_->DismissSubfolderPopup();
            }
            if (wparam == SIZE_MINIMIZED && address_bar_ && address_bar_->IsAutocompletePopupOpen()) {
                address_bar_->DismissAutocompletePopup();
            }
            if (tab_bar_) {
                tab_bar_->SetWindowMaximizedState(is_max);
            }
            if (wparam == SIZE_MINIMIZED) {
                ReleaseFrozenGdiSnapshot();
                surface_.SuspendSurfaceResources();
            } else {
                if (gdi_snapshot_frozen_) {
                    (void)SetBlurSuppressedByOcclusion(false);
                }
                surface_.Resize(w_px, h_px, GetDpi());
                ArrangeFiveZones();
                SaveWindowGeometryToStateStore();
                if (IsVisible()) {
                    ClearGdiRedirectionBitmap();
                }
                RenderFrame();
            }
            if (!in_size_move_loop_ && on_blur_budget_state_changed_) {
                on_blur_budget_state_changed_();
            }
            return 0;
        }

        case WM_MOVE: {
            SaveWindowGeometryToStateStore();
            break;
        }

        case WM_TIMER: {
            if (wparam == kTimerIdStateFlushDebounce) {
                ::KillTimer(GetHwnd(), kTimerIdStateFlushDebounce);
                if (state_store_ != nullptr) {
                    if (!state_store_->FlushIfDue() && state_store_->IsDirty()) {
                        ::SetTimer(GetHwnd(), kTimerIdStateFlushDebounce, 120, nullptr);
                    }
                }
                return 0;
            }
            if (wparam == kTimerIdNavTransitionFallback) {
                ::KillTimer(GetHwnd(), kTimerIdNavTransitionFallback);
                if (pending_directory_transition_) {
                    pending_directory_transition_ = false;
                    const ui::Widget* prev_focused = widget_host_.GetFocusedWidget();
                    const bool prev_kb = widget_host_.IsFocusFromKeyboard();
                    const bool should_focus_list =
                        (prev_focused == nullptr) ||
                        (prev_focused == custom_center_view_.get()) ||
                        (prev_focused == file_list_viewport_.get());
                    if (custom_center_view_) {
                        custom_center_view_->SetVisible(false);
                    }
                    if (file_list_viewport_) {
                        file_list_viewport_->SetVisible(true);
                        file_list_viewport_->BindSnapshot(nullptr, false);
                    }
                    ArrangeFiveZones();
                    if (should_focus_list) {
                        FocusActiveCenterView(prev_kb);
                    }
                    RenderFrame();
                }
                return 0;
            }
            if (wparam == kSearchTrack2DebounceTimerId) {
                CancelSearchTrack2DebounceTimer();
                if (const auto* active = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
                    active != nullptr &&
                    HasNonWhitespace(active->search_query) &&
                    !IsRecycleBinVirtualPath(active->current_path) &&
                    on_search_dispatched_) {
                    on_search_dispatched_(
                        active->current_path,
                        active->search_query,
                        true,
                        false);
                    RenderFrame();
                }
                return 0;
            }
            if (wparam == kSlowRenameTimerId) {
                ::KillTimer(GetHwnd(), kSlowRenameTimerId);
                if (file_list_viewport_) {
                    file_list_viewport_->HandleSlowRenameTimer();
                    RenderFrame();
                }
                return 0;
            }
            break;
        }

        case WM_DEVICECHANGE: {
            // DBT_DEVICEARRIVAL (0x8000) / DBT_DEVICEREMOVECOMPLETE (0x8004) / DBT_DEVNODES_CHANGED (0x0007)
            DWORD unit_mask = 0;
            bool is_media_event = false;
            const bool has_vol_broadcast = os::DriveStorageUtils::TryParseDeviceChangeVolumeBroadcast(
                lparam, unit_mask, is_media_event);

            if (wparam == 0x8000 || wparam == 0x8004 || wparam == 0x0007) {
                if (has_vol_broadcast && unit_mask != 0) {
                    std::vector<std::wstring> icon_inval_paths;
                    for (int i = 0; i < 26; ++i) {
                        if ((unit_mask & (1u << i)) != 0) {
                            const wchar_t letter = static_cast<wchar_t>(L'A' + i);
                            os::DriveStorageUtils::InvalidateCachedDriveInfo(letter);
                            DirectoryEnumerator::InvalidateCachedDriveLabel(letter);
                            icon_inval_paths.push_back(std::wstring{letter, L':', L'\\'});
                        }
                    }
                    if (!icon_inval_paths.empty() && host_ctx_.iconPipeline != nullptr) {
                        host_ctx_.iconPipeline->InvalidatePaths(icon_inval_paths);
                    }
                } else if (wparam == 0x8000 || wparam == 0x8004) {
                    os::DriveStorageUtils::InvalidateCachedDriveInfo(0);
                }
            }

            if (on_device_change_) {
                on_device_change_(wparam, lparam);
            }

            if (wparam == 0x8000 || wparam == 0x8004 || wparam == 0x0007) {
                if (host_ctx_.threadPool && host_ctx_.eventBus) {
                    shell_view::PortableDeviceManager::RefreshAsync(
                        host_ctx_.threadPool, host_ctx_.eventBus, nullptr, true);
                }
                if (wparam == 0x8004 && tab_bar_) {
                    const DWORD present_mask = ::GetLogicalDrives();
                    for (int i = 0; i < 26; ++i) {
                        const DWORD bit = (1u << i);
                        const bool removed_letter = ((present_mask & bit) == 0);
                        // DBTF_MEDIA ejects a physical disc / SD card while the drive letter remains.
                        const bool removed_media = (has_vol_broadcast && (unit_mask & bit) != 0);
                        if (removed_letter || removed_media) {
                            (void)tab_bar_->EvacuateTabsOnDrive(static_cast<wchar_t>(L'A' + i));
                        }
                    }
                }
                if (wparam == 0x8000 && has_vol_broadcast && unit_mask != 0 && tab_bar_) {
                    // Auto-reload the active tab if a disc/media was inserted into the drive it is viewing.
                    if (const ExplorerTabState* active_tab = tab_bar_->GetActiveTab()) {
                        const wchar_t active_drv =
                            os::DriveStorageUtils::TryExtractDriveLetter(active_tab->current_path);
                        if (active_drv >= L'A' && active_drv <= L'Z' &&
                            (unit_mask & (1u << (active_drv - L'A'))) != 0) {
                            OnActiveTabSwitched(*active_tab, false);
                        }
                    }
                }
                if (nav_sidebar_) {
                    nav_sidebar_->RefreshSidebarEntries();
                }
                if (tab_bar_) {
                    tab_bar_->RefreshTabTitles();
                }
                SyncCommandBarState();
                RenderFrame();
            }
            break;
        }

        case WM_XBUTTONDOWN:
        case WM_NCXBUTTONDOWN: {
            // Mouse side buttons XBUTTON1 (Back) & XBUTTON2 (Forward)
            const WORD xbtn = GET_XBUTTON_WPARAM(wparam);
            if (xbtn == XBUTTON1 && tab_bar_) {
                (void)tab_bar_->GoBack();
                RenderFrame();
                return TRUE;
            }
            if (xbtn == XBUTTON2 && tab_bar_) {
                (void)tab_bar_->GoForward();
                RenderFrame();
                return TRUE;
            }
            break;
        }

        case WM_XBUTTONUP:
        case WM_NCXBUTTONUP: {
            // Consume XBUTTONUP so DefWindowProcW does not synthesize a duplicate WM_APPCOMMAND!
            const WORD xbtn = GET_XBUTTON_WPARAM(wparam);
            if (xbtn == XBUTTON1 || xbtn == XBUTTON2) {
                return TRUE;
            }
            break;
        }

        case WM_APPCOMMAND: {
            const short cmd = GET_APPCOMMAND_LPARAM(lparam);
            if (cmd == APPCOMMAND_BROWSER_BACKWARD && tab_bar_) {
                (void)tab_bar_->GoBack();
                RenderFrame();
                return TRUE;
            }
            if (cmd == APPCOMMAND_BROWSER_FORWARD && tab_bar_) {
                (void)tab_bar_->GoForward();
                RenderFrame();
                return TRUE;
            }
            if (cmd == APPCOMMAND_BROWSER_REFRESH) {
                RefreshActiveView();
                return TRUE;
            }
            if (cmd == APPCOMMAND_BROWSER_SEARCH && address_bar_) {
                address_bar_->FocusSearchBox();
                RenderFrame();
                return TRUE;
            }
            break;
        }

        case WM_SYSCHAR: {
            auto& shared_popup = ui::PopupMenuWindow::Shared();
            if (shared_popup.IsMenuOpen() && shared_popup.GetOwnerMenuHwnd() == GetHwnd() &&
                shared_popup.HandleOwnerWindowKeyboardMessage(msg, wparam, lparam)) {
                return 0;
            }
            const wchar_t ch = static_cast<wchar_t>(wparam);
            if (ch == L'd' || ch == L'D' || ch == L'p' || ch == L'P' || ch == L'\r') {
                return 0; // Suppress Win32 DefWindowProcW MessageBeep on handled Alt shortcuts
            }
            break;
        }

        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_IME_ENDCOMPOSITION: {
            auto& shared_popup = ui::PopupMenuWindow::Shared();
            if (shared_popup.IsMenuOpen() && shared_popup.GetOwnerMenuHwnd() == GetHwnd() &&
                shared_popup.HandleOwnerWindowKeyboardMessage(msg, wparam, lparam)) {
                return 0;
            }
            break;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            {
                auto& shared_popup = ui::PopupMenuWindow::Shared();
                if (shared_popup.IsMenuOpen() && shared_popup.GetOwnerMenuHwnd() == GetHwnd() &&
                    shared_popup.HandleOwnerWindowKeyboardMessage(msg, wparam, lparam)) {
                    if (surface_.IsValid() && surface_.HasDirtyRegion()) {
                        RenderFrame();
                    }
                    return 0;
                }
            }
            const uint32_t vk = static_cast<uint32_t>(wparam);
            const ui::KeyModifiers mods = ui::QueryCurrentKeyModifiers();
            if (address_bar_ && address_bar_->IsSubfolderPopupOpen()) {
                const bool alt =
                    ((static_cast<uint32_t>(lparam) & 0x20000000u) != 0) ||
                    ui::HasKeyModifier(mods, ui::KeyModifiers::Alt);
                if (alt && (vk == VK_TAB || vk == VK_F4)) {
                    address_bar_->DismissSubfolderPopup(false);
                    RenderFrame();
                    break;
                }
                if (vk == VK_ESCAPE) {
                    address_bar_->DismissSubfolderPopup(true);
                    RenderFrame();
                    return 0;
                }
                break;
            }
            if (HandleWindowAcceleratorKey(vk, mods)) {
                RenderFrame();
                return 0;
            }
            // If no widget currently holds focus (e.g., after clicking blank chrome or closing a dialog),
            // automatically route navigation/action keys to the active center view instead of dropping them.
            if (msg == WM_KEYDOWN && widget_host_.GetFocusedWidget() == nullptr) {
                const bool is_nav_or_action_key =
                    (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT ||
                     vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
                     vk == VK_RETURN || vk == VK_SPACE || vk == VK_DELETE ||
                     vk == VK_F2 || vk == VK_APPS ||
                     (vk == VK_F10 && ui::HasKeyModifier(mods, ui::KeyModifiers::Shift)));
                if (is_nav_or_action_key) {
                    FocusActiveCenterView(true);
                }
            }
            break;
        }

        case WM_CHAR: {
            auto& shared_popup = ui::PopupMenuWindow::Shared();
            if (shared_popup.IsMenuOpen() && shared_popup.GetOwnerMenuHwnd() == GetHwnd() &&
                shared_popup.HandleOwnerWindowKeyboardMessage(msg, wparam, lparam)) {
                return 0;
            }
            if (address_bar_ && address_bar_->IsSubfolderPopupOpen()) {
                break;
            }
            if (widget_host_.GetFocusedWidget() == nullptr && static_cast<wchar_t>(wparam) >= 0x20) {
                FocusActiveCenterView(true);
            }
            break;
        }

        case WM_SYSCOMMAND: {
            if ((wparam & 0xFFF0) == SC_MINIMIZE) {
                core::SwapChainSurface::NotifyWindowBeforeMinimize(GetHwnd());
            }
            break;
        }

        case WM_CLOSE: {
            SaveWindowGeometryToStateStore();
            if (on_window_closed_) {
                auto cb = std::move(on_window_closed_);
                on_window_closed_ = nullptr;
                cb(this);
            } else {
                CloseAndDestroy();
            }
            return 0;
        }

        default:
            break;
    }

    if (msg == WM_LBUTTONDOWN && file_list_viewport_ != nullptr &&
        !file_list_viewport_->IsMarqueeActive()) {
        file_list_viewport_->NotifyHostPointerSessionEnded();
    }

    const bool was_list_inline_renaming =
        (msg == WM_KEYDOWN) &&
        file_list_viewport_ != nullptr &&
        file_list_viewport_->IsVisible() &&
        file_list_viewport_->IsInlineRenaming();

    if (auto res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam)) {
        if (was_list_inline_renaming &&
            file_list_viewport_ != nullptr &&
            !file_list_viewport_->IsInlineRenaming() &&
            widget_host_.GetFocusedWidget() == nullptr) {
            file_list_viewport_->OnInlineRenameFinishedFromKeyboard();
        }
        if ((msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED) && file_list_viewport_ != nullptr) {
            file_list_viewport_->NotifyHostPointerSessionEnded();
        }
        if (GetHwnd() != nullptr && ::IsWindow(GetHwnd()) && surface_.IsValid() &&
            surface_.HasDirtyRegion()) {
            const bool defer_to_wm_paint =
                ((msg == WM_MOUSEMOVE) &&
                 ((wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)) ||
                (msg == WM_MOUSEWHEEL) ||
                (msg == WM_MOUSEHWHEEL) ||
                (msg == WM_TIMER);
            if (!defer_to_wm_paint) {
                RenderFrame();
            }
        }
        return res;
    }

    if (msg == WM_CONTEXTMENU && lparam == static_cast<LPARAM>(-1)) {
        if (dynamic_cast<ui::InlineEditBox*>(widget_host_.GetFocusedWidget()) == nullptr &&
            !ui::PopupMenuWindow::Shared().IsMenuOpen()) {
            const uint32_t dpi = GetDpi();
            POINT pt{
                DipToPhysical(center_zone_rect_dip_.left + 32.0f, dpi),
                DipToPhysical(center_zone_rect_dip_.top + 48.0f, dpi)};
            ::ClientToScreen(GetHwnd(), &pt);
            ui::PopupMenuPlacement placement{};
            placement.anchor_pt = PointI{pt.x, pt.y};
            placement.monitor = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST);
            OpenToolbarActionsMenu(placement);
            return 0;
        }
    }

    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void FileExplorerWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    Win32Window::OnDpiChanged(new_dpi, suggested_rect);
    widget_host_.SetDpi(new_dpi);
    if (gdi_snapshot_frozen_) {
        (void)SetBlurSuppressedByOcclusion(false);
    }
    const SizeI client_px = GetClientSizePx();
    surface_.Resize((std::max)(1, client_px.width), (std::max)(1, client_px.height), new_dpi);
    ArrangeFiveZones();
    if (IsVisible()) {
        ClearGdiRedirectionBitmap();
    }
    RenderFrame();
}

void FileExplorerWindow::OnPaint() {
    PAINTSTRUCT ps{};
    HDC hdc = ::BeginPaint(GetHwnd(), &ps);
    if (gdi_snapshot_frozen_) {
        PaintFrozenGdiSnapshot(hdc);
    } else {
        RenderFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

void FileExplorerWindow::RenderFrame() {
    if (!IsValid() || !surface_.IsValid()) {
        return;
    }
    if (gdi_snapshot_frozen_) {
        dirty_while_frozen_ = true;
        return;
    }
    widget_host_.SetForceOpaqueSurface(!IsGlassBackdropActive());
    if (command_bar_ && show_command_bar_) {
        const DWORD seq = ::GetClipboardSequenceNumber();
        if (seq != last_clipboard_seq_) {
            last_clipboard_seq_ = seq;
            command_bar_->RefreshPasteCapability(
                shell_view::FileOperationEngine::CanPasteFilesFromClipboard());
        }
    }
    (void)widget_host_.RenderToSurface(std::nullopt, false);
}

void FileExplorerWindow::CancelSearchTrack2DebounceTimer() noexcept {
    if (search_track2_debounce_armed_) {
        search_track2_debounce_armed_ = false;
        if (IsValid()) {
            ::KillTimer(GetHwnd(), kSearchTrack2DebounceTimerId);
        }
    }
}

void FileExplorerWindow::SaveWindowGeometryToStateStore() {
    if (state_store_ == nullptr || !IsValid() || ::IsIconic(GetHwnd())) {
        return;
    }
    FileManagerWindowState ws = state_store_->GetWindowState();
    ws.is_maximized = (::IsZoomed(GetHwnd()) != FALSE);
    if (!ws.is_maximized) {
        const RectI bounds = GetWindowBounds();
        ws.pos_x = bounds.left;
        ws.pos_y = bounds.top;
        ws.width_dip = PxToDip(bounds.Width());
        ws.height_dip = PxToDip(bounds.Height());
    }
    state_store_->UpdateWindowState(ws);
}

// ============================================================================
// Inbound Window OLE Drag-and-Drop Routing
// ============================================================================

void FileExplorerWindow::RegisterWindowOleDropTarget() {
    if (drag_drop_engine_ == nullptr || !IsValid()) {
        return;
    }

    const auto alive = alive_token_;
    shell_view::WindowDropTargetCallbacks cbs{};
    cbs.on_hit_test = [this, alive](PointI screen_pt, std::span<const std::wstring> dragged_files) {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return shell_view::DropTargetHitResult{};
        }
        return HitTestWindowOleDrop(screen_pt, dragged_files);
    };
    cbs.on_drag_over = [this, alive](PointI, std::span<const std::wstring>, const shell_view::DropTargetHitResult&) {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        RenderFrame();
    };
    cbs.on_drag_enter = cbs.on_drag_over;
    cbs.on_custom_drop = [this, alive](
                             PointI,
                             std::span<const std::wstring> dropped_files,
                             const shell_view::DropTargetHitResult& hit,
                             DWORD,
                             DWORD* inout_effect) -> bool {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return false;
        }
        if (inout_effect != nullptr && *inout_effect != DROPEFFECT_NONE &&
            hit.kind != shell_view::DropEntityKind::None && !dropped_files.empty()) {
            if (file_list_viewport_) {
                file_list_viewport_->NotifyBeforeFileMutation(dropped_files);
            }
            if (tab_bar_) {
                tab_bar_->InvalidateInactiveTabSnapshots();
            }
        }
        return false;
    };
    cbs.on_drag_leave = [this, alive]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        if (tab_bar_) {
            tab_bar_->ClearOleDragHover();
        }
        if (file_list_viewport_) {
            file_list_viewport_->StopOleDragEdgeAutoScroll();
        }
        if (nav_sidebar_) {
            nav_sidebar_->ClearDropIndicator();
        }
        if (custom_center_view_ && on_custom_view_ole_drop_hit_test_) {
            (void)on_custom_view_ole_drop_hit_test_(
                custom_center_view_, PointF{-10000.0f, -10000.0f}, {});
        }
        RenderFrame();
    };
    cbs.on_hover_dwell = [this, alive](uint64_t hover_dwell_id, PointI) {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        if (nav_sidebar_ && nav_sidebar_->HandleHoverDwellTrigger(hover_dwell_id)) {
            RenderFrame();
        }
    };

    (void)drag_drop_engine_->RegisterWindowDropTarget(GetHwnd(), std::move(cbs));
}

shell_view::DropTargetHitResult FileExplorerWindow::HitTestWindowOleDrop(
    PointI screen_pt,
    std::span<const std::wstring> dragged_files) {
    shell_view::DropTargetHitResult res{};
    if (!IsValid()) {
        return res;
    }

    POINT client_pt{screen_pt.x, screen_pt.y};
    ::ScreenToClient(GetHwnd(), &client_pt);
    const PointF win_dip{PxToDip(client_pt.x), PxToDip(client_pt.y)};

    if (tab_bar_ && !tab_bar_->GetBounds().Contains(win_dip)) {
        tab_bar_->ClearOleDragHover();
    }
    if (nav_sidebar_ && !nav_sidebar_->GetBounds().Contains(win_dip)) {
        nav_sidebar_->ClearDropIndicator();
    }
    if (custom_center_view_ && custom_center_view_->IsVisible() &&
        !custom_center_view_->GetBounds().Contains(win_dip) && on_custom_view_ole_drop_hit_test_) {
        (void)on_custom_view_ole_drop_hit_test_(
            custom_center_view_, PointF{-10000.0f, -10000.0f}, {});
    }

    // 1. Check Tab Bar (drop onto any ordinary directory tab header moves/copies into that tab's folder)
    if (tab_bar_ && tab_bar_->GetBounds().Contains(win_dip)) {
        if (file_list_viewport_) file_list_viewport_->StopOleDragEdgeAutoScroll();
        return tab_bar_->HitTestOleDropTarget(win_dip);
    }

    // 2. Check Address Breadcrumb Bar (drop onto any parent capsule moves/copies into ancestor!)
    if (address_bar_ && address_bar_->GetBounds().Contains(win_dip)) {
        if (file_list_viewport_) file_list_viewport_->StopOleDragEdgeAutoScroll();
        if (auto target_folder = address_bar_->HitTestBreadcrumbDropTarget(win_dip)) {
            res.kind = shell_view::DropEntityKind::SubFolderItem;
            res.target_display_name = TabBarController::ResolvePathDisplayTitle(*target_folder);
            res.target_path = std::move(*target_folder);
        }
        return res;
    }

    // 2.5 Check Command Bar (prevent drops from falling through behind command bar)
    if (command_bar_ && command_bar_->IsVisible() && command_bar_->GetBounds().Contains(win_dip)) {
        if (file_list_viewport_) file_list_viewport_->StopOleDragEdgeAutoScroll();
        return res;
    }

    // 3. Check Left Navigation Sidebar (Quick Access pin, Drive/Folder drop, Recycle Bin delete)
    if (nav_sidebar_ && nav_sidebar_->IsVisible() && nav_sidebar_->GetBounds().Contains(win_dip)) {
        if (file_list_viewport_) file_list_viewport_->StopOleDragEdgeAutoScroll();
        return nav_sidebar_->HitTestDropTarget(win_dip, dragged_files);
    }

    // 4. Check Active Custom Center View ("This PC" Drive Cards or "Recycle Bin" View)
    if (custom_center_view_ && custom_center_view_->IsVisible() &&
        custom_center_view_->GetBounds().Contains(win_dip) && on_custom_view_ole_drop_hit_test_) {
        if (file_list_viewport_) file_list_viewport_->StopOleDragEdgeAutoScroll();
        if (auto custom_hit = on_custom_view_ole_drop_hit_test_(
                custom_center_view_, win_dip, dragged_files)) {
            return *custom_hit;
        }
        return res;
    }

    // 5. Check Center FileListViewport (Subfolder, .exe, or folder background + 32 DIP edge auto-scroll)
    if (file_list_viewport_ && file_list_viewport_->IsVisible() &&
        file_list_viewport_->GetBounds().Contains(win_dip)) {
        // Guard async tab/folder transition so a mid-switch viewport never hit-tests the previous tab's snapshot
        if (pending_directory_transition_ || !file_list_viewport_->GetSnapshot()) {
            file_list_viewport_->StopOleDragEdgeAutoScroll();
            if (const auto* active = tab_bar_ ? tab_bar_->GetActiveTab() : nullptr;
                active != nullptr && !active->current_path.empty() &&
                !IsSpecialVirtualViewPath(active->current_path) &&
                active->current_path != shell_view::kVirtualPathNetwork &&
                active->current_path != shell_view::kClsidNetwork &&
                !shell_view::IsLinuxWslRootPath(active->current_path) &&
                !shell_view::IsUncHostRootPath(active->current_path) &&
                !shell_view::IsControlPanelVirtualPath(active->current_path)) {
                res.kind = shell_view::DropEntityKind::FolderOrBlankBackground;
                res.target_path = active->current_path;
                res.target_display_name = active->title;
            }
            return res;
        }
        return file_list_viewport_->HitTestOleDropTarget(win_dip, dragged_files);
    }

    if (file_list_viewport_) {
        file_list_viewport_->StopOleDragEdgeAutoScroll();
    }
    return res;
}

} // namespace liteshell::modules::file_manager
