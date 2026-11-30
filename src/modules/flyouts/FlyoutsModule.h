#pragma once

#include <memory>
#include "core/bus/IShellModule.h"

namespace liteshell::modules {

// Creates the L4 Flyouts Module instance (Calendar, Quick Settings & Hardware Mini OSD).
// Exposes only the factory function.
[[nodiscard]] std::unique_ptr<IShellModule> CreateFlyoutsModule();

} // namespace liteshell::modules
