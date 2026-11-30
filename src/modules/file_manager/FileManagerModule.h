#pragma once

#include "core/bus/IShellModule.h"

namespace liteshell::modules {

[[nodiscard]] std::unique_ptr<IShellModule> CreateFileManagerModule();

} // namespace liteshell::modules
