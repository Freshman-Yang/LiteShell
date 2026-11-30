#pragma once

#include "core/config/ConfigCenter.h"
#include "plugins/launcher/providers/SettingsProvider.h"
#include <atomic>
#include <string>
#include <vector>

namespace liteshell::plugins::launcher {

class Win32Provider {
public:
    // Must be called on an STA-initialized thread so CLSID_ShellLink runs in-proc with zero marshaling.
    static std::vector<SearchItem> ScanStartMenuApps(
        const std::vector<std::wstring>& custom_paths = {},
        const std::atomic<bool>* alive_flag = nullptr);

    static std::vector<SearchItem> ScanStartMenuAppsConfigured(
        const std::vector<core::LauncherCustomRoot>& custom_roots,
        const std::vector<std::string>& disabled_default_sources,
        const std::atomic<bool>* alive_flag = nullptr);

    // Unified scan across all configured roots (.lnk prioritized over .exe with target+args dedup).
    static std::vector<SearchItem> ScanUnifiedRoots(
        const std::vector<core::LauncherCustomRoot>& scan_roots,
        const std::atomic<bool>* alive_flag = nullptr);

    // Must be called on an STA-initialized thread (used by "Open file location" on .lnk targets).
    [[nodiscard]] static std::wstring ResolveLnkTarget(const std::wstring& lnk_path);
};

} // namespace liteshell::plugins::launcher
