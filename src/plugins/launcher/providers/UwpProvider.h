#pragma once

#include "plugins/launcher/providers/SettingsProvider.h"
#include <atomic>
#include <vector>

namespace liteshell::plugins::launcher {

class UwpProvider {
public:
    // Must be called on an MTA-initialized thread.
    static std::vector<SearchItem> ScanUwpApps(const std::atomic<bool>* alive_flag = nullptr);
};

} // namespace liteshell::plugins::launcher
