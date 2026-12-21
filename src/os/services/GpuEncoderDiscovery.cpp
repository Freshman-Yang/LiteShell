#include "os/pch.h"
#include "os/services/GpuEncoderDiscovery.h"

#include "common/WorkerProtocol.h"
#include "os/system/WorkerProcess.h"
#include <atomic>
#include <mfapi.h>
#include <mfidl.h>
#include <unordered_map>

namespace liteshell::os {

namespace {

using Microsoft::WRL::ComPtr;

// Local GUID constants so LiteShell.OS does not require linking mfuuid.lib or mfplat.lib.
constexpr GUID kMftCategoryVideoEncoder = {
    0xf79eac7d, 0xe545, 0x4387, {0xbd, 0xee, 0xd6, 0x47, 0xd7, 0xbd, 0xe4, 0x2a}};
constexpr GUID kMfMediaTypeVideo = {
    0x73646976, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kMfVideoFormatH264 = {
    0x34363248, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kMfVideoFormatHevc = {
    0x43564548, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kMfVideoFormatAv1 = {
    0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kMftEnumAdapterLuid = {
    0x1d39518c, 0xe220, 0x4da8, {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};
constexpr GUID kMfTransformFlagsAttr = {
    0x9359bb7e, 0x6275, 0x46c4, {0xa0, 0x25, 0x1c, 0x01, 0xe4, 0x5f, 0x1a, 0x86}};

using FnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
using FnMFStartup = HRESULT(STDAPICALLTYPE*)(ULONG, DWORD);
using FnMFShutdown = HRESULT(STDAPICALLTYPE*)();
using FnMFCreateAttributes = HRESULT(STDAPICALLTYPE*)(IMFAttributes**, UINT32);
using FnMFTEnum2 = HRESULT(STDAPICALLTYPE*)(
    GUID,
    UINT32,
    const MFT_REGISTER_TYPE_INFO*,
    const MFT_REGISTER_TYPE_INFO*,
    IMFAttributes*,
    IMFActivate***,
    UINT32*);

[[nodiscard]] bool IsHardwareAdapterDesc(const DXGI_ADAPTER_DESC1& desc) noexcept {
    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
        return false;
    }
    // Microsoft Basic Render Driver (WARP)
    if (desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu) {
        return false;
    }
    return true;
}

[[nodiscard]] uint32_t CountAttachedDesktopOutputs(IDXGIAdapter1* adapter) noexcept {
    if (adapter == nullptr) {
        return 0;
    }
    uint32_t count = 0;
    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIOutput> output;
        const HRESULT hr = adapter->EnumOutputs(idx, &output);
        if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || output == nullptr) {
            break;
        }
        DXGI_OUTPUT_DESC odesc{};
        if (SUCCEEDED(output->GetDesc(&odesc)) && odesc.AttachedToDesktop != FALSE) {
            ++count;
        }
    }
    return count;
}

[[nodiscard]] ComPtr<IDXGIFactory1> CreateFactory1Dynamic() noexcept {
    HMODULE dxgi_mod = ::LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dxgi_mod == nullptr) {
        return nullptr;
    }
    auto* fn = reinterpret_cast<FnCreateDXGIFactory1>(
        ::GetProcAddress(dxgi_mod, "CreateDXGIFactory1"));
    ComPtr<IDXGIFactory1> factory;
    if (fn != nullptr) {
        (void)fn(IID_PPV_ARGS(&factory));
    }
    // Keep dxgi.dll loaded while COM factory is alive? dxgi.dll is already loaded by the shell
    // render engine, and COM objects hold their own module refs; FreeLibrary balances LoadLibrary.
    ::FreeLibrary(dxgi_mod);
    return factory;
}

struct DynamicMfProber {
    HMODULE mod{nullptr};
    FnMFStartup fn_startup{nullptr};
    FnMFShutdown fn_shutdown{nullptr};
    FnMFCreateAttributes fn_create_attrs{nullptr};
    FnMFTEnum2 fn_enum2{nullptr};
    bool started{false};

    DynamicMfProber() noexcept {
        mod = ::LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod == nullptr) {
            return;
        }
        fn_startup = reinterpret_cast<FnMFStartup>(::GetProcAddress(mod, "MFStartup"));
        fn_shutdown = reinterpret_cast<FnMFShutdown>(::GetProcAddress(mod, "MFShutdown"));
        fn_create_attrs = reinterpret_cast<FnMFCreateAttributes>(
            ::GetProcAddress(mod, "MFCreateAttributes"));
        fn_enum2 = reinterpret_cast<FnMFTEnum2>(::GetProcAddress(mod, "MFTEnum2"));
        if (fn_startup != nullptr && fn_shutdown != nullptr && fn_create_attrs != nullptr &&
            fn_enum2 != nullptr) {
            if (SUCCEEDED(fn_startup(MF_VERSION, MFSTARTUP_LITE))) {
                started = true;
            }
        }
    }

    ~DynamicMfProber() noexcept {
        if (started && fn_shutdown != nullptr) {
            (void)fn_shutdown();
            started = false;
        }
        if (mod != nullptr) {
            ::FreeLibrary(mod);
            mod = nullptr;
        }
    }

    [[nodiscard]] bool SupportsHardwareCodec(const LUID& adapter_luid, const GUID& subtype) const noexcept {
        if (!started || fn_enum2 == nullptr || fn_create_attrs == nullptr) {
            return false;
        }

        ComPtr<IMFAttributes> enum_attrs;
        if (FAILED(fn_create_attrs(&enum_attrs, 1u)) || enum_attrs == nullptr) {
            return false;
        }
        const UINT64 luid64 =
            (static_cast<UINT64>(static_cast<UINT32>(adapter_luid.HighPart)) << 32u) |
            static_cast<UINT64>(adapter_luid.LowPart);
        (void)enum_attrs->SetUINT64(kMftEnumAdapterLuid, luid64);

        MFT_REGISTER_TYPE_INFO out_type{};
        out_type.guidMajorType = kMfMediaTypeVideo;
        out_type.guidSubtype = subtype;

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        const UINT32 flags =
            MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER;
        const HRESULT hr = fn_enum2(
            kMftCategoryVideoEncoder,
            flags,
            nullptr,
            &out_type,
            enum_attrs.Get(),
            &activates,
            &count);
        if (FAILED(hr) || activates == nullptr) {
            return false;
        }

        bool found_hw = false;
        for (UINT32 i = 0; i < count; ++i) {
            if (activates[i] != nullptr) {
                UINT32 mft_flags = 0;
                if (SUCCEEDED(activates[i]->GetUINT32(kMfTransformFlagsAttr, &mft_flags)) &&
                    (mft_flags & MFT_ENUM_FLAG_HARDWARE) != 0) {
                    found_hw = true;
                }
                activates[i]->Release();
            }
        }
        ::CoTaskMemFree(activates);
        return found_hw;
    }

    [[nodiscard]] bool SupportsSoftwareCodec(const GUID& subtype) const noexcept {
        if (!started || fn_enum2 == nullptr) {
            return false;
        }

        MFT_REGISTER_TYPE_INFO out_type{};
        out_type.guidMajorType = kMfMediaTypeVideo;
        out_type.guidSubtype = subtype;

        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        const UINT32 flags =
            MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_LOCALMFT |
            MFT_ENUM_FLAG_SORTANDFILTER;
        const HRESULT hr = fn_enum2(
            kMftCategoryVideoEncoder,
            flags,
            nullptr,
            &out_type,
            nullptr,
            &activates,
            &count);
        if (FAILED(hr) || activates == nullptr) {
            return false;
        }

        bool found_sw = false;
        for (UINT32 i = 0; i < count; ++i) {
            if (activates[i] != nullptr) {
                UINT32 mft_flags = 0;
                if (SUCCEEDED(activates[i]->GetUINT32(kMfTransformFlagsAttr, &mft_flags)) &&
                    (mft_flags & MFT_ENUM_FLAG_HARDWARE) == 0) {
                    found_sw = true;
                }
                activates[i]->Release();
            }
        }
        ::CoTaskMemFree(activates);
        return found_sw;
    }
};

[[nodiscard]] std::wstring CleanGpuDisplayName(std::wstring_view raw_name) {
    // Strip trademark noise like "(R)", "(TM)", "(C)", "®", "™" and collapse spaces.
    std::wstring cleaned;
    cleaned.reserve(raw_name.size());
    auto eq_ci = [](wchar_t a, wchar_t b) noexcept {
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        return a == b;
    };
    auto match_ci = [&](size_t pos, std::wstring_view token) noexcept {
        if (pos + token.size() > raw_name.size()) {
            return false;
        }
        for (size_t i = 0; i < token.size(); ++i) {
            if (!eq_ci(raw_name[pos + i], token[i])) {
                return false;
            }
        }
        return true;
    };

    bool prev_space = true;
    for (size_t i = 0; i < raw_name.size();) {
        if (match_ci(i, L"(TM)")) {
            i += 4u;
            continue;
        }
        if (match_ci(i, L"(R)") || match_ci(i, L"(C)")) {
            i += 3u;
            continue;
        }
        const wchar_t ch = raw_name[i];
        if (ch == L'\u00AE' || ch == L'\u2122') {
            ++i;
            continue;
        }
        if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') {
            if (!prev_space) {
                cleaned.push_back(L' ');
                prev_space = true;
            }
            ++i;
            continue;
        }
        cleaned.push_back(ch);
        prev_space = false;
        ++i;
    }
    while (!cleaned.empty() && cleaned.back() == L' ') {
        cleaned.pop_back();
    }

    auto strip_trailing_ci = [&](std::wstring_view suffix) {
        if (cleaned.size() <= suffix.size() + 6u) {
            return;
        }
        const size_t start = cleaned.size() - suffix.size();
        for (size_t i = 0; i < suffix.size(); ++i) {
            if (!eq_ci(cleaned[start + i], suffix[i])) {
                return;
            }
        }
        cleaned.resize(start);
        while (!cleaned.empty() && cleaned.back() == L' ') {
            cleaned.pop_back();
        }
    };

    // Trim redundant trailing words ("Intel Arc A770 Graphics" -> "Intel Arc A770",
    // "Qualcomm Adreno X1-85 GPU" -> "Qualcomm Adreno X1-85") while keeping mid-name
    // words intact ("Intel UHD Graphics 770").
    strip_trailing_ci(L" Graphics");
    strip_trailing_ci(L" GPU");

    return cleaned.empty() ? std::wstring(raw_name) : cleaned;
}

std::atomic<int> g_sw_hevc_cache{-1};

[[nodiscard]] bool ProbeEncodersViaWorker(
    std::vector<GpuAdapterOption>& out_adapters,
    bool& out_has_sw_hevc) noexcept {
    try {
        WorkerProcess worker;
        if (!worker.Launch(L"--probe-encoders")) {
            return false;
        }
        worker.CloseWritePipe();

        worker::WorkerMessageType resp_type{};
        std::vector<uint8_t> resp_payload;
        if (!worker.ReadFrameWithTimeout(resp_type, resp_payload, 5000u) ||
            resp_type != worker::WorkerMessageType::ProbeEncodersResponse) {
            worker.Terminate();
            return false;
        }
        (void)worker.WaitAndShutdown(1000u);

        worker::ByteReader r(resp_payload);
        uint8_t sw_hevc = 0;
        uint32_t count = 0;
        if (!r.ReadU8(sw_hevc) || !r.ReadU32(count) || count > 64u) {
            return false;
        }

        std::vector<GpuAdapterOption> parsed;
        parsed.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            GpuAdapterOption opt{};
            uint32_t luid_low = 0;
            int32_t luid_high = 0;
            uint8_t h264 = 0;
            uint8_t hevc = 0;
            uint8_t av1 = 0;
            if (!r.ReadString(opt.id) ||
                !r.ReadWString(opt.name) ||
                !r.ReadU32(opt.vendor_id) ||
                !r.ReadU32(opt.device_id) ||
                !r.ReadU32(opt.subsys_id) ||
                !r.ReadU32(opt.revision) ||
                !r.ReadU32(luid_low) ||
                !r.ReadI32(luid_high) ||
                !r.ReadU64(opt.dedicated_vram_bytes) ||
                !r.ReadU32(opt.attached_outputs) ||
                !r.ReadU8(h264) ||
                !r.ReadU8(hevc) ||
                !r.ReadU8(av1)) {
                return false;
            }
            opt.luid.LowPart = luid_low;
            opt.luid.HighPart = luid_high;
            opt.supports_hw_h264 = (h264 != 0);
            opt.supports_hw_hevc = (hevc != 0);
            opt.supports_hw_av1 = (av1 != 0);
            parsed.push_back(std::move(opt));
        }

        out_has_sw_hevc = (sw_hevc != 0);
        g_sw_hevc_cache.store(out_has_sw_hevc ? 1 : 0, std::memory_order_release);
        out_adapters = std::move(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

std::string FormatGpuPersistentId(const DXGI_ADAPTER_DESC1& desc) {
    return std::format(
        "{:04x}:{:04x}:{:08x}:{:x}",
        static_cast<uint32_t>(desc.VendorId),
        static_cast<uint32_t>(desc.DeviceId),
        static_cast<uint32_t>(desc.SubSysId),
        static_cast<uint32_t>(desc.Revision));
}

std::vector<GpuAdapterOption> EnumerateEncodingGpuAdaptersInProcess(bool probe_codecs) noexcept {
    std::vector<GpuAdapterOption> result;
    try {
        ComPtr<IDXGIFactory1> factory = CreateFactory1Dynamic();
        if (factory == nullptr) {
            return result;
        }

        std::unordered_map<std::string, size_t> id_to_index;

        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hr = factory->EnumAdapters1(idx, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || adapter == nullptr) {
                break;
            }

            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || !IsHardwareAdapterDesc(desc)) {
                continue;
            }

            GpuAdapterOption opt{};
            opt.id = FormatGpuPersistentId(desc);
            opt.name = desc.Description;
            opt.vendor_id = desc.VendorId;
            opt.device_id = desc.DeviceId;
            opt.subsys_id = desc.SubSysId;
            opt.revision = desc.Revision;
            opt.luid = desc.AdapterLuid;
            opt.dedicated_vram_bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
            opt.attached_outputs = CountAttachedDesktopOutputs(adapter.Get());

            // Deduplicate virtual/IDD render-only clones (e.g., MuMu / Parsec virtual display
            // adapters sharing the primary GPU's exact PCI identity). Prefer the node that owns
            // attached physical outputs.
            if (const auto it = id_to_index.find(opt.id); it != id_to_index.end()) {
                auto& existing = result[it->second];
                if (opt.attached_outputs > existing.attached_outputs ||
                    (opt.attached_outputs == existing.attached_outputs &&
                     opt.dedicated_vram_bytes > existing.dedicated_vram_bytes)) {
                    existing = std::move(opt);
                }
                continue;
            }

            id_to_index.emplace(opt.id, result.size());
            result.push_back(std::move(opt));
        }

        if (probe_codecs && !result.empty()) {
            DynamicMfProber prober;
            if (prober.started) {
                for (auto& gpu : result) {
                    gpu.supports_hw_h264 =
                        prober.SupportsHardwareCodec(gpu.luid, kMfVideoFormatH264);
                    gpu.supports_hw_hevc =
                        prober.SupportsHardwareCodec(gpu.luid, kMfVideoFormatHevc);
                    gpu.supports_hw_av1 =
                        prober.SupportsHardwareCodec(gpu.luid, kMfVideoFormatAv1);
                }
            }
        }
    } catch (...) {
    }
    return result;
}

std::vector<GpuAdapterOption> EnumerateEncodingGpuAdapters(bool probe_codecs) noexcept {
    if (!probe_codecs) {
        return EnumerateEncodingGpuAdaptersInProcess(false);
    }

    std::vector<GpuAdapterOption> adapters;
    bool sw_hevc = false;
    if (ProbeEncodersViaWorker(adapters, sw_hevc)) {
        return adapters;
    }
    // Safe fallback if worker is unavailable or crashed: pure DXGI hardware list (zero MF in Host).
    return EnumerateEncodingGpuAdaptersInProcess(false);
}

ComPtr<IDXGIAdapter1> FindGpuAdapterByPersistentId(std::string_view persistent_id) noexcept {
    if (persistent_id.empty()) {
        return nullptr;
    }

    try {
        ComPtr<IDXGIFactory1> factory = CreateFactory1Dynamic();
        if (factory == nullptr) {
            return nullptr;
        }

        ComPtr<IDXGIAdapter1> best_match;
        uint32_t best_outputs = 0;
        bool has_match = false;

        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hr = factory->EnumAdapters1(idx, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || adapter == nullptr) {
                break;
            }

            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || !IsHardwareAdapterDesc(desc)) {
                continue;
            }

            if (FormatGpuPersistentId(desc) != persistent_id) {
                continue;
            }

            const uint32_t outputs = CountAttachedDesktopOutputs(adapter.Get());
            if (!has_match || outputs > best_outputs) {
                best_match = std::move(adapter);
                best_outputs = outputs;
                has_match = true;
            }
        }
        return best_match;
    } catch (...) {
        return nullptr;
    }
}

std::wstring FormatGpuAdapterDisplayLabel(const GpuAdapterOption& adapter) {
    if (adapter.name.empty()) {
        return L"GPU";
    }
    const std::wstring clean_name = CleanGpuDisplayName(adapter.name);
    if (adapter.dedicated_vram_bytes >= (512ULL * 1024ULL * 1024ULL)) {
        const double gb =
            static_cast<double>(adapter.dedicated_vram_bytes) / (1024.0 * 1024.0 * 1024.0);
        const uint32_t rounded_gb = static_cast<uint32_t>(std::lround(gb));
        if (rounded_gb >= 1u) {
            return std::format(L"{} ({} GB)", clean_name, rounded_gb);
        }
    }
    return clean_name;
}

std::wstring FormatGpuAdapterCodecsSummary(const GpuAdapterOption& adapter) {
    std::wstring out;
    auto append = [&](std::wstring_view token) {
        if (!out.empty()) {
            out += L" · ";
        }
        out.append(token);
    };
    if (adapter.supports_hw_h264) {
        append(L"H.264");
    }
    if (adapter.supports_hw_hevc) {
        append(L"H.265");
    }
    if (adapter.supports_hw_av1) {
        append(L"AV1");
    }
    return out;
}

bool HasSoftwareHevcEncoderInProcess() noexcept {
    try {
        DynamicMfProber prober;
        return prober.started && prober.SupportsSoftwareCodec(kMfVideoFormatHevc);
    } catch (...) {
        return false;
    }
}

bool HasSoftwareHevcEncoder() noexcept {
    const int cached = g_sw_hevc_cache.load(std::memory_order_acquire);
    if (cached >= 0) {
        return cached != 0;
    }
    std::vector<GpuAdapterOption> adapters;
    bool sw_hevc = false;
    if (ProbeEncodersViaWorker(adapters, sw_hevc)) {
        return sw_hevc;
    }
    return false;
}

} // namespace liteshell::os
