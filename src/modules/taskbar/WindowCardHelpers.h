#pragma once

#include "os/pch.h"
#include "common/Types.h"
#include "core/bus/IShellModule.h"
#include "shell_view/IconExtractionPipeline.h"
#include "WindowTracker.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace liteshell::modules::taskbar {

[[nodiscard]] bool EqualsIgnoreCaseAsciiW(std::wstring_view a, std::wstring_view b) noexcept;

[[nodiscard]] bool IsExplorerBinaryTarget(std::wstring_view target) noexcept;
[[nodiscard]] bool IsHostBinaryTarget(std::wstring_view target) noexcept;
[[nodiscard]] bool IsFileManagerGroup(const TaskbarAppGroup& group) noexcept;
[[nodiscard]] bool IsControlPanelGroup(const TaskbarAppGroup& group) noexcept;
[[nodiscard]] bool IsSettingsGroup(const TaskbarAppGroup& group) noexcept;

struct TaskbarGroupIconPlan {
    std::filesystem::path cached_png_path;
    shell_view::IconExtractionRequest pipeline_request{};
    bool has_pipeline_request = false;
};

[[nodiscard]] TaskbarGroupIconPlan BuildTaskbarGroupIconPlan(
    const TaskbarAppGroup& group,
    const ShellHostContext& ctx,
    uint32_t target_px,
    bool suppress_auto_overlays = false);

[[nodiscard]] RectI FitAspectRatioBox(
    const RectI& container,
    int32_t src_w,
    int32_t src_h) noexcept;

[[nodiscard]] RectI QueryWindowNormalRectNonBlocking(
    HWND hwnd,
    HMONITOR fallback_mon) noexcept;

void SendCloseToWindowSafe(HWND hwnd) noexcept;

[[nodiscard]] std::wstring DeriveWindowFallbackTitle(const TrackedWindowInstance& inst);

class WindowCardIconCache {
public:
    inline static constexpr size_t kDefaultMaxEntries = 256;

    void Clear() noexcept {
        icon_cache_.clear();
        transient_frame_icons_.clear();
    }

    void ClearTransient() noexcept {
        transient_frame_icons_.clear();
    }

    void ClearPersistentOnly() noexcept {
        icon_cache_.clear();
    }

    [[nodiscard]] ID2D1Bitmap1* ResolveDecodedIconBitmap(
        const ShellHostContext& ctx,
        const os::DecodedIconBitmap& bmp,
        size_t max_entries = kDefaultMaxEntries);

    [[nodiscard]] ID2D1Bitmap1* ResolveCardIconBitmap(
        const ShellHostContext& ctx,
        const TrackedWindowInstance& inst,
        uint32_t dpi,
        float desired_dip,
        std::function<void()> on_async_ready,
        size_t max_entries = kDefaultMaxEntries);

private:
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> icon_cache_;
    std::vector<Microsoft::WRL::ComPtr<ID2D1Bitmap1>> transient_frame_icons_;
};

} // namespace liteshell::modules::taskbar
