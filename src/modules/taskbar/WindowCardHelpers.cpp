#include "WindowCardHelpers.h"

#include "common/Constants.h"
#include "common/I18n.h"
#include "core/render/RenderEngine.h"
#include "os/system/UiAccessClient.h"
#include "os/window/ShellHooks.h"
#include "shell_view/DesktopNamespaceModel.h"

#include <algorithm>
#include <cmath>

namespace liteshell::modules::taskbar {

bool EqualsIgnoreCaseAsciiW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca - L'A' + L'a');
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb - L'A' + L'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

namespace {

[[nodiscard]] bool EndsWithIgnoreCaseAsciiW(
    std::wstring_view str,
    std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    return EqualsIgnoreCaseAsciiW(str.substr(str.size() - suffix.size()), suffix);
}

} // namespace

bool IsExplorerBinaryTarget(std::wstring_view target) noexcept {
    return EndsWithIgnoreCaseAsciiW(target, L"\\explorer.exe") ||
           EndsWithIgnoreCaseAsciiW(target, L"/explorer.exe") ||
           EqualsIgnoreCaseAsciiW(target, L"explorer.exe");
}

bool IsHostBinaryTarget(std::wstring_view target) noexcept {
    if (EqualsIgnoreCaseAsciiW(target, kHostExecutableName)) {
        return true;
    }
    const size_t suffix_len = std::wstring_view(kHostExecutableName).size();
    return target.size() > suffix_len &&
           (target[target.size() - suffix_len - 1] == L'\\' ||
            target[target.size() - suffix_len - 1] == L'/') &&
           EndsWithIgnoreCaseAsciiW(target, kHostExecutableName);
}

bool IsFileManagerGroup(const TaskbarAppGroup& group) noexcept {
    return (group.aumid == kFileManagerAumid) ||
           (group.pinned_item.aumid == kFileManagerAumid) ||
           (group.pinned_item.id == "builtin-filemgr");
}

bool IsControlPanelGroup(const TaskbarAppGroup& group) noexcept {
    if (IsControlPanelAumid(group.aumid) ||
        IsControlPanelAumid(group.pinned_item.aumid) ||
        shell_view::IsControlPanelVirtualPath(group.pinned_item.target) ||
        shell_view::IsControlPanelVirtualPath(group.exe_or_target_path) ||
        (shell_view::IsControlPanelExecutablePath(group.pinned_item.target) &&
         group.pinned_item.args.empty()) ||
        (shell_view::IsControlPanelExecutablePath(group.exe_or_target_path) &&
         group.pinned_item.args.empty())) {
        return true;
    }
    if (const auto* primary = group.GetPrimaryInstance()) {
        if (IsControlPanelAumid(primary->aumid)) {
            return true;
        }
    }
    return false;
}

bool IsSettingsGroup(const TaskbarAppGroup& group) noexcept {
    if (EqualsIgnoreCaseAsciiW(group.aumid, kSettingsAumid) ||
        EqualsIgnoreCaseAsciiW(group.pinned_item.aumid, kSettingsAumid) ||
        EqualsIgnoreCaseAsciiW(group.pinned_item.target, kSettingsTargetUri) ||
        EqualsIgnoreCaseAsciiW(group.exe_or_target_path, kSettingsTargetUri)) {
        return true;
    }
    if (const auto* primary = group.GetPrimaryInstance()) {
        if (EqualsIgnoreCaseAsciiW(primary->aumid, kSettingsAumid)) {
            return true;
        }
    }
    return false;
}

TaskbarGroupIconPlan BuildTaskbarGroupIconPlan(
    const TaskbarAppGroup& group,
    const ShellHostContext& ctx,
    uint32_t target_px,
    bool suppress_auto_overlays) {
    TaskbarGroupIconPlan plan{};
    const bool is_file_manager_group = IsFileManagerGroup(group);
    const bool is_control_panel_group = IsControlPanelGroup(group);
    const bool is_settings_group = IsSettingsGroup(group);
    const bool skip_stale_control_panel_cache =
        is_control_panel_group && IsExplorerBinaryTarget(group.pinned_item.target);

    if (!is_file_manager_group && !skip_stale_control_panel_cache &&
        group.is_pinned && ctx.pinnedMgr != nullptr && !group.pinned_item.icon_cache.empty()) {
        plan.cached_png_path = ctx.pinnedMgr->ResolveCachedIconFullPath(group.pinned_item);
    }

    auto& req = plan.pipeline_request;
    if (is_file_manager_group) {
        wchar_t win_dir[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
        req.path_or_aumid = (len > 0 && len < MAX_PATH)
                                ? (std::wstring(win_dir, len) + L"\\explorer.exe")
                                : L"C:\\Windows\\explorer.exe";
        req.is_uwp_aumid = false;
    } else if (is_control_panel_group) {
        req.path_or_aumid = std::wstring(shell_view::kVirtualPathControlPanel);
        req.is_uwp_aumid = false;
    } else if (is_settings_group) {
        req.path_or_aumid = kSettingsAumid;
        req.is_uwp_aumid = false;
    } else {
        req.path_or_aumid =
            (!group.aumid.empty() && group.is_uwp)
                ? group.aumid
                : (!group.exe_or_target_path.empty() ? group.exe_or_target_path
                                                     : group.pinned_item.target);
        req.is_uwp_aumid = group.is_uwp && !group.aumid.empty();
        if (group.pinned_item.type == "folder") {
            req.item_kind = shell_view::ShellItemKind::Directory;
        }
    }
    req.target_size_px = target_px;
    req.allow_content_thumbnail = false;
    req.suppress_auto_overlays = suppress_auto_overlays;
    plan.has_pipeline_request = !req.path_or_aumid.empty();
    return plan;
}

RectI FitAspectRatioBox(
    const RectI& container,
    int32_t src_w,
    int32_t src_h) noexcept {
    const int32_t box_w = (std::max)(1, container.Width());
    const int32_t box_h = (std::max)(1, container.Height());
    if (src_w <= 0 || src_h <= 0) {
        return container;
    }

    const float scale_x = static_cast<float>(box_w) / static_cast<float>(src_w);
    const float scale_y = static_cast<float>(box_h) / static_cast<float>(src_h);
    const float scale = (std::min)(scale_x, scale_y);

    const int32_t fit_w = (std::max)(
        1, static_cast<int32_t>(std::lround(static_cast<float>(src_w) * scale)));
    const int32_t fit_h = (std::max)(
        1, static_cast<int32_t>(std::lround(static_cast<float>(src_h) * scale)));
    const int32_t x = container.left + (box_w - fit_w) / 2;
    const int32_t y = container.top + (box_h - fit_h) / 2;
    return RectI::FromXYWH(x, y, fit_w, fit_h);
}

RectI QueryWindowNormalRectNonBlocking(HWND hwnd, HMONITOR fallback_mon) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) {
        return {};
    }

    if (!::IsIconic(hwnd)) {
        RECT ext{};
        if (SUCCEEDED(::DwmGetWindowAttribute(
                hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext, sizeof(ext))) &&
            ext.right > ext.left && ext.bottom > ext.top) {
            return RectI{ext.left, ext.top, ext.right, ext.bottom};
        }
        RECT wr{};
        if (::GetWindowRect(hwnd, &wr) && wr.right > wr.left && wr.bottom > wr.top) {
            return RectI{wr.left, wr.top, wr.right, wr.bottom};
        }
    }

    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (::GetWindowPlacement(hwnd, &wp)) {
        if ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0 || wp.showCmd == SW_SHOWMAXIMIZED) {
            HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (!mon) {
                mon = fallback_mon;
            }
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (mon && ::GetMonitorInfoW(mon, &mi) &&
                mi.rcWork.right > mi.rcWork.left && mi.rcWork.bottom > mi.rcWork.top) {
                return RectI{mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom};
            }
        }
        if (wp.rcNormalPosition.right > wp.rcNormalPosition.left &&
            wp.rcNormalPosition.bottom > wp.rcNormalPosition.top) {
            return RectI{
                wp.rcNormalPosition.left,
                wp.rcNormalPosition.top,
                wp.rcNormalPosition.right,
                wp.rcNormalPosition.bottom};
        }
    }
    return {};
}

void SendCloseToWindowSafe(HWND hwnd) noexcept {
    if (!hwnd || !::IsWindow(hwnd)) {
        return;
    }
    if (!os::ShellHooks::IsWindowCloaked(hwnd)) {
        DWORD target_pid = 0;
        ::GetWindowThreadProcessId(hwnd, &target_pid);
        if (target_pid != 0) {
            (void)::AllowSetForegroundWindow(target_pid);
        }
        if (!::IsIconic(hwnd) && !::SetForegroundWindow(hwnd)) {
            (void)os::uiaccess::ActivateWindowViaHelper(hwnd);
        }
    }
    if (!os::uiaccess::PostMessageWithFallback(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0)) {
        (void)os::uiaccess::PostMessageWithFallback(hwnd, WM_CLOSE, 0, 0);
    }
}

std::wstring DeriveWindowFallbackTitle(const TrackedWindowInstance& inst) {
    if (!inst.title.empty()) {
        return inst.title;
    }
    if (!inst.thumbnail_tooltip.empty()) {
        return inst.thumbnail_tooltip;
    }
    if (!inst.exe_path.empty()) {
        const size_t sep = inst.exe_path.find_last_of(L"\\/");
        std::wstring_view base = (sep == std::wstring::npos)
                                     ? std::wstring_view(inst.exe_path)
                                     : std::wstring_view(inst.exe_path).substr(sep + 1);
        const size_t dot = base.find_last_of(L'.');
        if (dot != std::wstring_view::npos && dot > 0) {
            base = base.substr(0, dot);
        }
        if (!base.empty()) {
            return std::wstring(base);
        }
    }
    return std::wstring(TrZhEn(L"窗口", L"Window"));
}

ID2D1Bitmap1* WindowCardIconCache::ResolveDecodedIconBitmap(
    const ShellHostContext& ctx,
    const os::DecodedIconBitmap& bmp,
    size_t max_entries) {
    if (!bmp.IsValid() || !ctx.renderEngine) {
        return nullptr;
    }

    const uint64_t hash = bmp.pixel_hash;
    if (hash != 0) {
        auto it = icon_cache_.find(hash);
        if (it != icon_cache_.end() && it->second != nullptr) {
            return it->second.Get();
        }
    }

    auto bmp_res = ctx.renderEngine->CreateBitmapFromMemory(
        static_cast<uint32_t>(bmp.width),
        static_cast<uint32_t>(bmp.height),
        static_cast<uint32_t>(bmp.width) * 4u,
        bmp.premultiplied_bgra.data());
    if (!bmp_res.IsOk() || !bmp_res.Value()) {
        return nullptr;
    }

    ID2D1Bitmap1* raw_ptr = bmp_res.Value().Get();
    if (hash != 0 && icon_cache_.size() < max_entries) {
        icon_cache_[hash] = std::move(bmp_res.Value());
    } else {
        transient_frame_icons_.push_back(std::move(bmp_res.Value()));
    }
    return raw_ptr;
}

ID2D1Bitmap1* WindowCardIconCache::ResolveCardIconBitmap(
    const ShellHostContext& ctx,
    const TrackedWindowInstance& inst,
    uint32_t dpi,
    float desired_dip,
    std::function<void()> on_async_ready,
    size_t max_entries) {
    const bool is_file_manager = (inst.aumid == kFileManagerAumid);
    const bool is_settings_window = (inst.aumid == kSettingsAumid);
    const bool is_control_panel = IsControlPanelAumid(inst.aumid);
    const bool is_cabinet_explorer = (inst.class_name == L"CabinetWClass" && !is_control_panel);

    if (!is_file_manager && !is_settings_window && !is_control_panel && !is_cabinet_explorer &&
        !inst.is_uwp &&
        inst.runtime_icon_bitmap.IsValid() &&
        ((inst.runtime_icon_changed &&
          (desired_dip <= 24.0f || inst.runtime_icon_bitmap.width >= 32)) ||
         (inst.exe_missing_embedded_icon && inst.runtime_icon_bitmap.width >= 16))) {
        if (ID2D1Bitmap1* dyn_bmp = ResolveDecodedIconBitmap(ctx, inst.runtime_icon_bitmap, max_entries)) {
            return dyn_bmp;
        }
    }

    if (ctx.iconPipeline) {
        shell_view::IconExtractionRequest req{};
        if (is_file_manager) {
            wchar_t win_dir[MAX_PATH]{};
            const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
            req.path_or_aumid = (len > 0 && len < MAX_PATH)
                                    ? (std::wstring(win_dir, len) + L"\\explorer.exe")
                                    : L"C:\\Windows\\explorer.exe";
            req.is_uwp_aumid = false;
        } else if (is_control_panel) {
            req.path_or_aumid = std::wstring(shell_view::kVirtualPathControlPanel);
            req.is_uwp_aumid = false;
        } else if (is_settings_window) {
            req.path_or_aumid = kSettingsAumid;
            req.is_uwp_aumid = false;
        } else if (inst.is_uwp && !inst.aumid.empty()) {
            req.path_or_aumid = inst.aumid;
            req.is_uwp_aumid = true;
        } else if (!inst.exe_path.empty()) {
            req.path_or_aumid = inst.exe_path;
            req.is_uwp_aumid = false;
        }

        if (!req.path_or_aumid.empty()) {
            req.target_size_px = static_cast<uint32_t>(
                std::clamp(DipToPhysical(desired_dip, (dpi >= 96) ? dpi : 96), 16, 256));
            req.allow_content_thumbnail = false;
            if (ID2D1Bitmap1* hi_bmp = ctx.iconPipeline->RequestIconAsync(
                    req,
                    core::TextureCacheTier::DynamicLru,
                    [cb = std::move(on_async_ready)](uint64_t, ID2D1Bitmap1*) {
                        if (cb) {
                            cb();
                        }
                    })) {
                return hi_bmp;
            }
        }
    }

    return ResolveDecodedIconBitmap(ctx, inst.runtime_icon_bitmap, max_entries);
}

} // namespace liteshell::modules::taskbar
