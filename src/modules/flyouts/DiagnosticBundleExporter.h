#pragma once

#include <cstdint>
#include <string>

namespace liteshell::core {
class ConfigCenter;
class RenderEngine;
} // namespace liteshell::core

namespace liteshell::modules::flyouts {

struct DiagnosticExportResult {
    bool ok{false};
    std::wstring zip_path;
    std::wstring folder_path;
    std::wstring file_name;
    uint32_t file_count{0};
    uint64_t total_bytes{0};
    std::wstring error_message;
};

// Packs logs/*.log*, crash dump listing (without raw .dmp payloads), sanitized config.toml,
// and system/monitor/GPU diagnostics into a zero-dependency standard ZIP archive on Desktop
// (falling back to the logs directory if Desktop cannot be resolved).
[[nodiscard]] DiagnosticExportResult ExportDiagnosticBundleZip(
    const core::ConfigCenter* config_center,
    const core::RenderEngine* render_engine);

} // namespace liteshell::modules::flyouts
