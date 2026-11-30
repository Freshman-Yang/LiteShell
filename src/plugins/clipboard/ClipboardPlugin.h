#pragma once

#include "core/bus/IShellModule.h"
#include <memory>

namespace liteshell::plugins {

std::unique_ptr<IShellModule> CreateClipboardPlugin();

} // namespace liteshell::plugins
