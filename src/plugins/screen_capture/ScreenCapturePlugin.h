#pragma once

#include "core/bus/IShellModule.h"
#include <memory>

namespace liteshell::plugins {

[[nodiscard]] std::unique_ptr<IPlugin> CreateScreenCapturePlugin();

} // namespace liteshell::plugins
