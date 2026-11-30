#pragma once

#include "os/pch.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/SwapChainSurface.h"
#include "os/window/Win32Window.h"
#include "plugins/screen_capture/common/CaptureTypes.h"
#include "plugins/screen_capture/record/MediaOutputMuxer.h"
#include "plugins/screen_capture/record/WasapiAudioCapturer.h"
#include <functional>
#include <memory>

namespace liteshell::plugins::screen_capture {

struct RecordControlCallbacks {
    std::function<bool(const AudioCaptureConfig& initial_audio_config)> on_start;
    std::function<void(const AudioCaptureConfig& updated_audio_config)> on_audio_config_changed;
    std::function<void(bool paused)> on_pause_changed;
    std::function<void()> on_stop;
    std::function<void()> on_cancel;
};

class RecordControlWindow final : public os::Win32Window {
public:
    RecordControlWindow();
    ~RecordControlWindow() noexcept override;

    [[nodiscard]] bool ShowReadyBar(
        const ShellHostContext& ctx,
        const SelectionResult& selection,
        std::shared_ptr<const CaptureClock> clock,
        RecordControlCallbacks callbacks);

    void CloseControlBar() noexcept;
    void FocusBar() noexcept;
    void OnDeviceLostRecovered();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace liteshell::plugins::screen_capture
