#pragma once

#include "plugins/screen_capture/common/CaptureTypes.h"

namespace liteshell::plugins::screen_capture {

[[nodiscard]] std::unique_ptr<IRecordSession> StartRecordSession(
    const ShellHostContext& ctx,
    SessionFinishedCallback on_finished);

} // namespace liteshell::plugins::screen_capture
