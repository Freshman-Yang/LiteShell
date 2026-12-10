#pragma once

#include "os/pch.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::os {

struct GpuAdapterOption {
    // Persistent cross-reboot hardware key: "<vendor>:<device>:<subsys>:<rev>" (lowercase hex).
    std::string id;
    std::wstring name;
    uint32_t vendor_id{0};
    uint32_t device_id{0};
    uint32_t subsys_id{0};
    uint32_t revision{0};
    LUID luid{};
    uint64_t dedicated_vram_bytes{0};
    uint32_t attached_outputs{0};
    bool supports_hw_h264{false};
    bool supports_hw_hevc{false};
    bool supports_hw_av1{false};

    [[nodiscard]] bool HasAnyHwEncoder() const noexcept {
        return supports_hw_h264 || supports_hw_hevc || supports_hw_av1;
    }
};

// Formats a stable cross-reboot identifier from DXGI_ADAPTER_DESC1.
[[nodiscard]] std::string FormatGpuPersistentId(const DXGI_ADAPTER_DESC1& desc);

// Enumerates physical (non-software) DXGI adapters, deduplicating virtual/IDD render-only clones
// that share identical PCI hardware IDs while preferring adapters with attached desktop outputs.
// When probe_codecs is true, delegates Media Foundation hardware encoder probing to an ephemeral
// LiteShell.Worker.exe --probe-encoders child process so LiteShell.Host.exe never loads mfplat.dll.
[[nodiscard]] std::vector<GpuAdapterOption> EnumerateEncodingGpuAdapters(
    bool probe_codecs = true) noexcept;

// Direct in-process enumeration (used inside LiteShell.Worker.exe --probe-encoders or when
// probe_codecs is false for pure-DXGI lookup).
[[nodiscard]] std::vector<GpuAdapterOption> EnumerateEncodingGpuAdaptersInProcess(
    bool probe_codecs = true) noexcept;

// Resolves a saved persistent GPU ID back to a live hardware IDXGIAdapter1 (preferring the
// instance with attached outputs when multiple nodes share the same hardware ID).
[[nodiscard]] Microsoft::WRL::ComPtr<IDXGIAdapter1> FindGpuAdapterByPersistentId(
    std::string_view persistent_id) noexcept;

// Formats a concise user-facing label such as "Intel Arc A770 (16 GB)".
[[nodiscard]] std::wstring FormatGpuAdapterDisplayLabel(const GpuAdapterOption& adapter);

// Formats supported hardware codecs summary such as "H.264 · H.265 · AV1".
[[nodiscard]] std::wstring FormatGpuAdapterCodecsSummary(const GpuAdapterOption& adapter);

// Probes whether a software H.265 (HEVC) Media Foundation encoder is installed on the system
// (delegates to LiteShell.Worker.exe --probe-encoders and caches the result).
[[nodiscard]] bool HasSoftwareHevcEncoder() noexcept;

// Direct in-process software HEVC probe invoked inside LiteShell.Worker.exe --probe-encoders.
[[nodiscard]] bool HasSoftwareHevcEncoderInProcess() noexcept;

} // namespace liteshell::os
