#pragma once

#include "core/bus/IShellModule.h"

namespace liteshell::modules {

// Creates the L4 Desktop Host & Icon Grid module instance.
[[nodiscard]] std::unique_ptr<IShellModule> CreateDesktopModule();

} // namespace liteshell::modules
