#pragma once

#include "os/pch.h"
#include "core/render/BrushAndFontCache.h"
#include "os/window/Win32Window.h"
#include "plugins/screen_capture/common/CaptureTypes.h"
#include <functional>

namespace liteshell::plugins::screen_capture {

enum class IndicatorPhase : uint8_t {
    Ready = 0,
    Recording = 1,
    Paused = 2,
};

class RecordTargetIndicatorWindow final : public os::Win32Window {
public:
    using TargetDestroyedCallback = std::function<void()>;

    RecordTargetIndicatorWindow() = default;
    ~RecordTargetIndicatorWindow() noexcept override;

    [[nodiscard]] static constexpr bool ShouldShowForSelection(
        const SelectionResult& selection) noexcept {
        return selection.shape == SelectionShape::Rectangle ||
               selection.shape == SelectionShape::Window;
    }

    [[nodiscard]] bool ShowIndicator(
        const ShellHostContext& ctx,
        const SelectionResult& selection,
        HWND top_control_hwnd = nullptr,
        TargetDestroyedCallback on_target_destroyed = {});

    void SetPhase(IndicatorPhase phase);
    void CloseIndicator() noexcept;
    void OnDeviceLostRecovered();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    static void CALLBACK StaticWinEventProc(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG id_object,
        LONG id_child,
        DWORD event_thread,
        DWORD event_time) noexcept;

    void HandleWinEvent(DWORD event, HWND hwnd, LONG id_object, LONG id_child) noexcept;
    void InstallWindowEventHooks() noexcept;
    void UnhookWindowEvents() noexcept;

    void SyncTargetWindowState() noexcept;
    void EnsureControlBarOnTop() const noexcept;
    void RenderIndicator();

    ShellHostContext ctx_{};
    SelectionShape shape_{SelectionShape::Rectangle};
    IndicatorPhase phase_{IndicatorPhase::Ready};
    HWND target_window_{nullptr};
    HWND top_control_hwnd_{nullptr};
    TargetDestroyedCallback on_target_destroyed_;

    RectI outer_bounds_{};
    float corner_radius_px_{2.0f};
    bool indicator_visible_{false};
    bool destroy_notified_{false};

    HWINEVENTHOOK hook_movesize_{nullptr};
    HWINEVENTHOOK hook_object_{nullptr};
};

} // namespace liteshell::plugins::screen_capture
