#pragma once

#include "os/pch.h"
#include "core/bus/IShellModule.h"
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace liteshell::plugins::screen_capture {

struct MonitorSnapshotInfo {
    HMONITOR handle{nullptr};
    RectI bounds_px{};
    uint32_t dpi{kDefaultSystemDpi};
    bool is_primary{false};
};

struct CpuDesktopSnapshot {
    RectI virtual_bounds_px{};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t stride{0};
    std::vector<uint8_t> pixels_pbgra; // 32-bit premultiplied BGRA
    std::vector<MonitorSnapshotInfo> monitors;

    [[nodiscard]] bool IsValid() const noexcept {
        return width > 0 && height > 0 && stride >= width * 4u &&
               pixels_pbgra.size() >= static_cast<size_t>(stride) * height;
    }
};

struct WindowHitInfo {
    HWND hwnd{nullptr};
    RectI bounds_px{};
    std::wstring title;
};

enum class SelectionShape : uint8_t {
    Rectangle = 0,
    Window = 1,
    Fullscreen = 2,
    FreeformLasso = 3,
    AudioOnly = 4,
};

enum class OverlayPurpose : uint8_t {
    Snip = 0,
    RecordSelect = 1,
    TextExtractSelect = 2,
};

struct SelectionResult {
    bool accepted{false};
    SelectionShape shape{SelectionShape::Rectangle};
    RectI rect_px{};
    std::vector<PointI> lasso_points_px;
    HWND target_window{nullptr};
    HMONITOR target_monitor{nullptr};
};

using SessionFinishedCallback = std::function<void()>;

class ISessionBase {
public:
    virtual ~ISessionBase() = default;
    virtual void Cancel() noexcept = 0;
    virtual void OnDeviceLostRecovered() {}
};

class IRecordSession : public ISessionBase {
public:
    [[nodiscard]] virtual bool IsInControlOrRecordingPhase() const noexcept = 0;
    virtual void FocusControlBar() noexcept = 0;
};

} // namespace liteshell::plugins::screen_capture
