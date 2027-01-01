#pragma once

#include "os/pch.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace liteshell::modules::taskbar {

// Lightweight snapshot of a single visible interactive control on the taskbar,
// exposed on demand through Windows UI Automation (WM_GETOBJECT).
struct TaskbarUiaControlInfo {
    uint32_t runtime_id = 0;
    std::wstring name;
    std::wstring automation_id;
    RectI screen_rect_px{};
};

// Lazy, zero-overhead-until-queried Win32 UI Automation provider host for TaskbarWindow.
// Does not load UIAutomationCore.dll or allocate COM providers unless an external UIA
// client explicitly sends WM_GETOBJECT(UiaRootObjectId) to the taskbar HWND.
class TaskbarUiaProviderHost {
public:
    using CollectControlsCallback = std::function<std::vector<TaskbarUiaControlInfo>()>;

    TaskbarUiaProviderHost();
    ~TaskbarUiaProviderHost();

    TaskbarUiaProviderHost(const TaskbarUiaProviderHost&) = delete;
    TaskbarUiaProviderHost& operator=(const TaskbarUiaProviderHost&) = delete;

    // Handles WM_GETOBJECT. Returns a value only when lparam == UiaRootObjectId.
    [[nodiscard]] std::optional<LRESULT> HandleGetObject(
        HWND hwnd,
        WPARAM wparam,
        LPARAM lparam,
        const CollectControlsCallback& collect_controls_cb);

    // Detaches the owner callback and disconnects any active UIA root provider.
    void Shutdown() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool shutting_down_ = false;
};

} // namespace liteshell::modules::taskbar
