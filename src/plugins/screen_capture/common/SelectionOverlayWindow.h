#pragma once

#include "plugins/screen_capture/common/CaptureTypes.h"
#include "core/render/BrushAndFontCache.h"
#include "os/window/Win32Window.h"
#include <memory>

namespace liteshell::plugins::screen_capture {

// Transient borderless virtual-desktop overlay for Snip, Record target selection, and OCR region selection.
// Renders strictly on CPU via GDI 32bpp DIBSection + software ID2D1DCRenderTarget with zero GPU allocations,
// releasing all buffers and HWND immediately on close.
class SelectionOverlayWindow final : public os::Win32Window {
public:
    using CompletionCallback = std::function<void(SelectionResult result)>;

    SelectionOverlayWindow();
    ~SelectionOverlayWindow() noexcept override;

    [[nodiscard]] bool Start(
        const ShellHostContext& ctx,
        OverlayPurpose purpose,
        std::shared_ptr<const CpuDesktopSnapshot> frozen_snapshot,
        std::vector<WindowHitInfo> window_list,
        CompletionCallback on_complete);

    void CloseOverlay() noexcept;
    void OnDeviceLostRecovered();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnPaint() override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace liteshell::plugins::screen_capture
