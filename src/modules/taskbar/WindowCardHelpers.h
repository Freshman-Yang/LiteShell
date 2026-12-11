#pragma once

#include "os/pch.h"
#include "common/Types.h"
#include "core/bus/IShellModule.h"
#include "WindowTracker.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace liteshell::modules::taskbar {

[[nodiscard]] bool EqualsIgnoreCaseAsciiW(std::wstring_view a, std::wstring_view b) noexcept;

[[nodiscard]] bool IsControlPanelAumid(std::wstring_view aumid) noexcept;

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
