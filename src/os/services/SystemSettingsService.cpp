#include "os/pch.h"
#include "os/services/SystemSettingsService.h"
#include <cwctype>
#include <numeric>

namespace liteshell::os {

namespace {

// ============================================================================
// SDK-Independent Constants & Binary-Compatible Local Structs
// (Matches Windows 11 SDK 10.0.26100.0 exact layout regardless of NTDDI_VERSION)
// ============================================================================

constexpr UINT32 kQdcVirtualRefreshRateAware = 0x00000040u;
constexpr UINT32 kSdcVirtualRefreshRateAware = 0x00020000u;
constexpr UINT32 kDisplayConfigPathBoostRefreshRate = 0x00000010u;

constexpr INT32 kDisplayConfigDeviceInfoGetDpiScale = -3;
constexpr INT32 kDisplayConfigDeviceInfoSetDpiScale = -4;
constexpr UINT32 kDisplayConfigDeviceInfoGetAdvancedColorInfo = 9u;
constexpr UINT32 kDisplayConfigDeviceInfoSetAdvancedColorState = 10u;
constexpr UINT32 kDisplayConfigDeviceInfoGetAdvancedColorInfo2 = 15u;
constexpr UINT32 kDisplayConfigDeviceInfoSetHdrState = 16u;

constexpr UINT32 kAdvancedColorModeHdr = 2u;

constexpr std::array<uint32_t, 12> kWindowsDpiScales = {
    100u, 125u, 150u, 175u, 200u, 225u, 250u, 300u, 350u, 400u, 450u, 500u
};

struct DisplayConfigSourceDpiScaleGet {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    INT32 minScaleRel;
    INT32 curScaleRel;
    INT32 maxScaleRel;
};

struct DisplayConfigSourceDpiScaleSet {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    INT32 scaleRel;
};

struct DisplayConfigGetAdvancedColorInfoLocal {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
    UINT32 colorEncoding;
    UINT32 bitsPerColorChannel;
};

struct DisplayConfigSetAdvancedColorStateLocal {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
};

struct DisplayConfigGetAdvancedColorInfo2Local {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
    UINT32 colorEncoding;
    UINT32 bitsPerColorChannel;
    UINT32 activeColorMode;
};

struct DisplayConfigSetHdrStateLocal {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
};

static_assert(sizeof(DisplayConfigGetAdvancedColorInfoLocal) == sizeof(DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO));
static_assert(sizeof(DisplayConfigSetAdvancedColorStateLocal) == sizeof(DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE));
static_assert(sizeof(DisplayConfigGetAdvancedColorInfo2Local) == 36u);
static_assert(sizeof(DisplayConfigSetHdrStateLocal) == 24u);

// Power Overlay & Timeout GUIDs
constexpr GUID kGuidOverlayBestPowerEfficiency = {
    0x961cc777u, 0x2547u, 0x4f9du, {0x81u, 0x74u, 0x7du, 0x86u, 0x18u, 0x1bu, 0x8au, 0x7au}
};
constexpr GUID kGuidOverlayBalanced = {
    0x00000000u, 0x0000u, 0x0000u, {0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u}
};
constexpr GUID kGuidSchemeBalanced = {
    0x381b4222u, 0xf694u, 0x41f0u, {0x96u, 0x85u, 0xffu, 0x5bu, 0xb2u, 0x60u, 0xdfu, 0x2eu}
};
constexpr GUID kGuidOverlayBestPerformance = {
    0xded574b5u, 0x45a0u, 0x4f42u, {0x87u, 0x37u, 0x46u, 0x34u, 0x5cu, 0x09u, 0xc2u, 0x38u}
};

constexpr GUID kGuidVideoSubgroup = {
    0x7516B95Fu, 0xF776u, 0x4464u, {0x8Cu, 0x53u, 0x06u, 0x16u, 0x7Fu, 0x40u, 0xCCu, 0x99u}
};
constexpr GUID kGuidVideoPowerdownTimeout = {
    0x3C0BC021u, 0xC8A8u, 0x4E07u, {0xA9u, 0x73u, 0x6Bu, 0x14u, 0xCBu, 0xCBu, 0x2Bu, 0x7Eu}
};
constexpr GUID kGuidSleepSubgroup = {
    0x238C9FA8u, 0x0AADu, 0x41EDu, {0x83u, 0xF4u, 0x97u, 0xBEu, 0x24u, 0x2Cu, 0x8Fu, 0x20u}
};
constexpr GUID kGuidStandbyTimeout = {
    0x29F6C1DBu, 0x86DAu, 0x48C5u, {0x9Fu, 0xDBu, 0xF2u, 0xB6u, 0x7Bu, 0x1Fu, 0x44u, 0xDAu}
};

using PfnPowerGetEffectiveOverlayScheme = DWORD(WINAPI*)(GUID* EffectiveOverlayGuid);
using PfnPowerGetActualOverlayScheme = DWORD(WINAPI*)(GUID* ActualOverlayGuid);
using PfnPowerSetActiveOverlayScheme = DWORD(WINAPI*)(const GUID* OverlaySchemeGuid);
using PfnPowerGetUserConfiguredPowerMode = DWORD(WINAPI*)(GUID* PowerModeGuid);
using PfnPowerSetUserConfiguredPowerMode = DWORD(WINAPI*)(const GUID* PowerModeGuid);

struct PowerOverlayApi {
    PfnPowerGetEffectiveOverlayScheme get_effective = nullptr;
    PfnPowerGetActualOverlayScheme get_actual = nullptr;
    PfnPowerSetActiveOverlayScheme set_active = nullptr;
    PfnPowerGetUserConfiguredPowerMode get_user_ac = nullptr;
    PfnPowerGetUserConfiguredPowerMode get_user_dc = nullptr;
    PfnPowerSetUserConfiguredPowerMode set_user_ac = nullptr;
    PfnPowerSetUserConfiguredPowerMode set_user_dc = nullptr;
};

[[nodiscard]] const PowerOverlayApi& GetPowerOverlayApi() noexcept {
    static const PowerOverlayApi s_api = []() noexcept -> PowerOverlayApi {
        PowerOverlayApi api{};
        HMODULE powrprof = ::GetModuleHandleW(L"powrprof.dll");
        if (!powrprof) {
            powrprof = ::LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (powrprof) {
            api.get_effective = reinterpret_cast<PfnPowerGetEffectiveOverlayScheme>(
                ::GetProcAddress(powrprof, "PowerGetEffectiveOverlayScheme"));
            api.get_actual = reinterpret_cast<PfnPowerGetActualOverlayScheme>(
                ::GetProcAddress(powrprof, "PowerGetActualOverlayScheme"));
            api.set_active = reinterpret_cast<PfnPowerSetActiveOverlayScheme>(
                ::GetProcAddress(powrprof, "PowerSetActiveOverlayScheme"));
            api.get_user_ac = reinterpret_cast<PfnPowerGetUserConfiguredPowerMode>(
                ::GetProcAddress(powrprof, "PowerGetUserConfiguredACPowerMode"));
            api.get_user_dc = reinterpret_cast<PfnPowerGetUserConfiguredPowerMode>(
                ::GetProcAddress(powrprof, "PowerGetUserConfiguredDCPowerMode"));
            api.set_user_ac = reinterpret_cast<PfnPowerSetUserConfiguredPowerMode>(
                ::GetProcAddress(powrprof, "PowerSetUserConfiguredACPowerMode"));
            api.set_user_dc = reinterpret_cast<PfnPowerSetUserConfiguredPowerMode>(
                ::GetProcAddress(powrprof, "PowerSetUserConfiguredDCPowerMode"));
        }
        return api;
    }();
    return s_api;
}

// ============================================================================
// CCD & GDI Internal Helpers
// ============================================================================

struct ActiveCcdConfig {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    bool virtual_rr_aware{false};
};

[[nodiscard]] bool QueryCcdWithFlags(
    UINT32 flags,
    std::vector<DISPLAYCONFIG_PATH_INFO>& out_paths,
    std::vector<DISPLAYCONFIG_MODE_INFO>& out_modes) {
    for (int attempt = 0; attempt < 4; ++attempt) {
        UINT32 path_count = 0;
        UINT32 mode_count = 0;
        const LONG size_rc = ::GetDisplayConfigBufferSizes(flags, &path_count, &mode_count);
        if (size_rc != ERROR_SUCCESS || path_count == 0) {
            return false;
        }
        out_paths.resize(path_count);
        out_modes.resize(mode_count);
        const LONG query_rc = ::QueryDisplayConfig(
            flags,
            &path_count,
            out_paths.data(),
            &mode_count,
            out_modes.data(),
            nullptr);
        if (query_rc == ERROR_SUCCESS) {
            out_paths.resize(path_count);
            out_modes.resize(mode_count);
            return true;
        }
        if (query_rc != ERROR_INSUFFICIENT_BUFFER) {
            return false;
        }
    }
    return false;
}

[[nodiscard]] bool QueryActiveCcdConfig(bool prefer_virtual_rr_aware, ActiveCcdConfig& out_cfg) {
    out_cfg = {};
    if (prefer_virtual_rr_aware &&
        QueryCcdWithFlags(
            QDC_ONLY_ACTIVE_PATHS | kQdcVirtualRefreshRateAware,
            out_cfg.paths,
            out_cfg.modes)) {
        out_cfg.virtual_rr_aware = true;
        return true;
    }
    if (QueryCcdWithFlags(QDC_ONLY_ACTIVE_PATHS, out_cfg.paths, out_cfg.modes)) {
        out_cfg.virtual_rr_aware = false;
        return true;
    }
    return false;
}

[[nodiscard]] bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<size_t> FindPathIndexByGdiDeviceName(
    const std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
    std::wstring_view gdi_device_name) {
    if (gdi_device_name.empty()) {
        return std::nullopt;
    }
    for (size_t i = 0; i < paths.size(); ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name{};
        source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source_name.header.size = sizeof(source_name);
        source_name.header.adapterId = paths[i].sourceInfo.adapterId;
        source_name.header.id = paths[i].sourceInfo.id;
        if (::DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) {
            continue;
        }
        const std::wstring_view view_name(source_name.viewGdiDeviceName);
        if (EqualsIgnoreCaseWide(view_name, gdi_device_name)) {
            return i;
        }
    }
    return std::nullopt;
}

[[nodiscard]] uint32_t RationalToRoundedHz(const DISPLAYCONFIG_RATIONAL& r) noexcept {
    if (r.Denominator == 0u || r.Numerator == 0u) {
        return 0u;
    }
    const double hz = static_cast<double>(r.Numerator) / static_cast<double>(r.Denominator);
    if (!std::isfinite(hz) || hz <= 0.0) {
        return 0u;
    }
    return static_cast<uint32_t>(std::lround(hz));
}

constexpr uint32_t kMinDrrPhysicalHz = 119u;
constexpr uint32_t kMinDrrVirtualHz = 59u;

[[nodiscard]] bool GuidsEqual(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

[[nodiscard]] PowerPerformanceMode PowerModeFromOverlayGuid(const GUID& overlay_guid) noexcept {
    if (GuidsEqual(overlay_guid, kGuidOverlayBestPowerEfficiency)) {
        return PowerPerformanceMode::BestPowerEfficiency;
    }
    if (GuidsEqual(overlay_guid, kGuidOverlayBestPerformance)) {
        return PowerPerformanceMode::BestPerformance;
    }
    if (GuidsEqual(overlay_guid, kGuidOverlayBalanced) ||
        GuidsEqual(overlay_guid, kGuidSchemeBalanced)) {
        return PowerPerformanceMode::Balanced;
    }
    return PowerPerformanceMode::Balanced;
}

[[nodiscard]] const GUID* OverlayGuidFromPowerMode(PowerPerformanceMode mode) noexcept {
    switch (mode) {
        case PowerPerformanceMode::BestPowerEfficiency:
            return &kGuidOverlayBestPowerEfficiency;
        case PowerPerformanceMode::BestPerformance:
            return &kGuidOverlayBestPerformance;
        case PowerPerformanceMode::Balanced:
        default:
            return &kGuidOverlayBalanced;
    }
}

[[nodiscard]] DISPLAYCONFIG_RATIONAL GetTargetPhysicalRational(
    const DISPLAYCONFIG_PATH_INFO& path,
    const std::vector<DISPLAYCONFIG_MODE_INFO>& modes) noexcept {
    const UINT32 idx = path.targetInfo.modeInfoIdx;
    if (idx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
        idx < modes.size() &&
        modes[idx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
        return modes[idx].targetMode.targetVideoSignalInfo.vSyncFreq;
    }
    return DISPLAYCONFIG_RATIONAL{0u, 0u};
}

[[nodiscard]] uint32_t GetTargetPhysicalHz(
    const DISPLAYCONFIG_PATH_INFO& path,
    const std::vector<DISPLAYCONFIG_MODE_INFO>& modes) noexcept {
    return RationalToRoundedHz(GetTargetPhysicalRational(path, modes));
}

[[nodiscard]] DISPLAYCONFIG_RATIONAL DivideRational(
    DISPLAYCONFIG_RATIONAL r,
    uint32_t divisor) noexcept {
    if (divisor == 0u || r.Numerator == 0u || r.Denominator == 0u) {
        return DISPLAYCONFIG_RATIONAL{0u, 1u};
    }
    uint64_t num = r.Numerator;
    uint64_t den = static_cast<uint64_t>(r.Denominator) * static_cast<uint64_t>(divisor);
    const uint64_t g = std::gcd(num, den);
    if (g > 1u) {
        num /= g;
        den /= g;
    }
    while (num > UINT32_MAX || den > UINT32_MAX) {
        num >>= 1u;
        den >>= 1u;
    }
    if (den == 0u) {
        den = 1u;
    }
    return DISPLAYCONFIG_RATIONAL{static_cast<UINT32>(num), static_cast<UINT32>(den)};
}

struct DrrVirtualRateCandidate {
    DISPLAYCONFIG_RATIONAL rational{};
    uint32_t rounded_hz{0};
};

[[nodiscard]] std::vector<DrrVirtualRateCandidate> BuildDrrVirtualRateCandidates(
    DISPLAYCONFIG_RATIONAL phys_rr,
    uint32_t cur_phys_hz) {
    std::vector<DrrVirtualRateCandidate> candidates;
    if (cur_phys_hz < kMinDrrPhysicalHz) {
        return candidates;
    }

    auto push_unique = [&](DISPLAYCONFIG_RATIONAL rr) {
        const uint32_t hz = RationalToRoundedHz(rr);
        if (hz < kMinDrrVirtualHz || hz >= cur_phys_hz) {
            return;
        }
        for (const auto& existing : candidates) {
            if (existing.rational.Numerator == rr.Numerator &&
                existing.rational.Denominator == rr.Denominator) {
                return;
            }
        }
        candidates.push_back(DrrVirtualRateCandidate{rr, hz});
    };

    const bool has_exact_phys = (phys_rr.Numerator != 0u && phys_rr.Denominator != 0u);

    // 1. Prefer 60 Hz virtual base rate to match native Windows 11 DRR (e.g. 60-120, 60-144, 60-180)
    if (has_exact_phys) {
        for (uint32_t divisor = 2u; divisor <= 6u; ++divisor) {
            const DISPLAYCONFIG_RATIONAL div_rr = DivideRational(phys_rr, divisor);
            const uint32_t div_hz = RationalToRoundedHz(div_rr);
            if (div_hz >= 59u && div_hz <= 61u) {
                push_unique(div_rr);
                break;
            }
        }
    }
    push_unique(DISPLAYCONFIG_RATIONAL{60000u, 1000u});

    // 2. Fallback to clean integer divisors (e.g. half-rate) only if driver rejects 60 Hz
    for (uint32_t divisor = 2u; divisor <= 4u; ++divisor) {
        const uint32_t approx_hz = (cur_phys_hz + divisor / 2u) / divisor;
        if (approx_hz < kMinDrrVirtualHz) {
            break;
        }
        if (has_exact_phys) {
            push_unique(DivideRational(phys_rr, divisor));
        }
        push_unique(DISPLAYCONFIG_RATIONAL{approx_hz * 1000u, 1000u});
    }

    return candidates;
}

[[nodiscard]] bool ValidateOrApplyDrrConfigStrict(
    const ActiveCcdConfig& base_cfg,
    size_t path_idx,
    DISPLAYCONFIG_RATIONAL virtual_rr,
    UINT32 sdc_action_flags) {
    auto paths = base_cfg.paths;
    auto modes = base_cfg.modes;
    auto& path = paths[path_idx];
    if (path.targetInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID) {
        return false;
    }
    path.flags |= kDisplayConfigPathBoostRefreshRate;
    path.targetInfo.refreshRate = virtual_rr;
    const LONG rc = ::SetDisplayConfig(
        static_cast<UINT32>(paths.size()),
        paths.data(),
        static_cast<UINT32>(modes.size()),
        modes.data(),
        sdc_action_flags | SDC_USE_SUPPLIED_DISPLAY_CONFIG | kSdcVirtualRefreshRateAware);
    return rc == ERROR_SUCCESS;
}

[[nodiscard]] std::optional<DrrVirtualRateCandidate> FindValidatedDrrCandidateForCurrentMode(
    const ActiveCcdConfig& ccd,
    size_t path_idx,
    uint32_t fallback_selected_hz) {
    const auto& path = ccd.paths[path_idx];
    const uint32_t path_rr_hz = RationalToRoundedHz(path.targetInfo.refreshRate);
    const uint32_t selected_hz = (path_rr_hz > 0u) ? path_rr_hz : fallback_selected_hz;
    if (selected_hz < kMinDrrPhysicalHz) {
        return std::nullopt;
    }

    const DISPLAYCONFIG_RATIONAL phys_rr = GetTargetPhysicalRational(path, ccd.modes);
    const uint32_t phys_hz = RationalToRoundedHz(phys_rr);
    if (phys_hz > 0u &&
        std::abs(static_cast<int32_t>(selected_hz) - static_cast<int32_t>(phys_hz)) > 2) {
        return std::nullopt;
    }

    const uint32_t cur_phys_hz = (phys_hz > 0u) ? phys_hz : selected_hz;
    const auto candidates = BuildDrrVirtualRateCandidates(phys_rr, cur_phys_hz);
    for (const auto& cand : candidates) {
        if (ValidateOrApplyDrrConfigStrict(ccd, path_idx, cand.rational, SDC_VALIDATE)) {
            return cand;
        }
    }
    return std::nullopt;
}

struct HdrQueryState {
    bool supported{false};
    bool enabled{false};
    bool used_v2{false};
};

[[nodiscard]] HdrQueryState QueryPathHdrState(const DISPLAYCONFIG_PATH_INFO& path) noexcept {
    HdrQueryState state{};
    DisplayConfigGetAdvancedColorInfo2Local color2{};
    color2.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(
        kDisplayConfigDeviceInfoGetAdvancedColorInfo2);
    color2.header.size = sizeof(color2);
    color2.header.adapterId = path.targetInfo.adapterId;
    color2.header.id = path.targetInfo.id;
    if (::DisplayConfigGetDeviceInfo(&color2.header) == ERROR_SUCCESS) {
        // bit 3 = advancedColorLimitedByPolicy,
        // bit 4 = highDynamicRangeSupported, bit 5 = highDynamicRangeUserEnabled,
        // activeColorMode == 2 = DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR
        state.used_v2 = true;
        const bool limited_by_policy = ((color2.value & 0x8u) != 0u);
        state.supported = !limited_by_policy && ((color2.value & 0x10u) != 0u);
        state.enabled =
            state.supported &&
            (color2.activeColorMode == kAdvancedColorModeHdr || (color2.value & 0x20u) != 0u);
        return state;
    }

    DisplayConfigGetAdvancedColorInfoLocal color1{};
    color1.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(
        kDisplayConfigDeviceInfoGetAdvancedColorInfo);
    color1.header.size = sizeof(color1);
    color1.header.adapterId = path.targetInfo.adapterId;
    color1.header.id = path.targetInfo.id;
    if (::DisplayConfigGetDeviceInfo(&color1.header) == ERROR_SUCCESS) {
        // bit 0 = advancedColorSupported, bit 1 = advancedColorEnabled,
        // bit 2 = wideColorEnforced, bit 3 = advancedColorForceDisabled
        const bool wcg_enforced = ((color1.value & 0x4u) != 0u);
        const bool force_disabled = ((color1.value & 0x8u) != 0u);
        state.supported = !force_disabled && !wcg_enforced && ((color1.value & 0x1u) != 0u);
        state.enabled = state.supported && ((color1.value & 0x2u) != 0u);
    }
    return state;
}

[[nodiscard]] bool WritePowerTimeoutSeconds(
    const GUID& subgroup,
    const GUID& setting,
    bool on_battery,
    uint32_t seconds) noexcept {
    GUID* active_scheme = nullptr;
    if (::PowerGetActiveScheme(nullptr, &active_scheme) != ERROR_SUCCESS ||
        active_scheme == nullptr) {
        return false;
    }
    const DWORD write_rc = on_battery
                               ? ::PowerWriteDCValueIndex(
                                     nullptr, active_scheme, &subgroup, &setting, seconds)
                               : ::PowerWriteACValueIndex(
                                     nullptr, active_scheme, &subgroup, &setting, seconds);
    bool ok = false;
    if (write_rc == ERROR_SUCCESS) {
        ok = (::PowerSetActiveScheme(nullptr, active_scheme) == ERROR_SUCCESS);
    }
    ::LocalFree(active_scheme);
    return ok;
}

} // namespace

// ============================================================================
// (A) Display Advanced Controls (CCD + GDI)
// ============================================================================

DisplayAdvancedInfo QueryDisplayAdvancedInfo(std::wstring_view gdi_device_name) {
    DisplayAdvancedInfo info{};
    info.gdi_device_name.assign(gdi_device_name);
    if (gdi_device_name.empty()) {
        return info;
    }

    DEVMODEW cur_dm{};
    cur_dm.dmSize = sizeof(cur_dm);
    const bool has_cur_dm =
        (::EnumDisplaySettingsExW(info.gdi_device_name.c_str(), ENUM_CURRENT_SETTINGS, &cur_dm, 0) !=
         FALSE);
    if (has_cur_dm) {
        info.orientation = cur_dm.dmDisplayOrientation;
        if ((cur_dm.dmFields & DM_POSITION) != 0u) {
            info.is_primary = (cur_dm.dmPosition.x == 0 && cur_dm.dmPosition.y == 0);
        }
    }

    ActiveCcdConfig ccd{};
    if (!QueryActiveCcdConfig(true, ccd)) {
        return info;
    }

    const auto path_idx_opt = FindPathIndexByGdiDeviceName(ccd.paths, gdi_device_name);
    if (!path_idx_opt.has_value()) {
        return info;
    }
    const size_t path_idx = *path_idx_opt;
    const auto& path = ccd.paths[path_idx];

    // Primary check from CCD source mode position
    if (path.sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
        path.sourceInfo.modeInfoIdx < ccd.modes.size() &&
        ccd.modes[path.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
        const auto& pos = ccd.modes[path.sourceInfo.modeInfoIdx].sourceMode.position;
        info.is_primary = (pos.x == 0 && pos.y == 0);
    }

    // 1. DPI Scale (DisplayConfigGetDeviceInfo type = -3)
    {
        DisplayConfigSourceDpiScaleGet dpi_get{};
        dpi_get.header.type =
            static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigDeviceInfoGetDpiScale);
        dpi_get.header.size = sizeof(dpi_get);
        dpi_get.header.adapterId = path.sourceInfo.adapterId;
        dpi_get.header.id = path.sourceInfo.id;
        if (::DisplayConfigGetDeviceInfo(&dpi_get.header) == ERROR_SUCCESS) {
            const INT32 max_table_idx = static_cast<INT32>(kWindowsDpiScales.size() - 1u);
            const INT32 rec_idx = std::clamp<INT32>(-dpi_get.minScaleRel, 0, max_table_idx);
            const INT32 cur_idx =
                std::clamp<INT32>(rec_idx + dpi_get.curScaleRel, 0, max_table_idx);
            const INT32 min_idx =
                std::clamp<INT32>(rec_idx + dpi_get.minScaleRel, 0, max_table_idx);
            const INT32 max_idx =
                std::clamp<INT32>(rec_idx + dpi_get.maxScaleRel, min_idx, max_table_idx);

            info.dpi_supported = true;
            info.recommended_dpi_percent = kWindowsDpiScales[static_cast<size_t>(rec_idx)];
            info.current_dpi_percent = kWindowsDpiScales[static_cast<size_t>(cur_idx)];
            info.dpi_values.reserve(static_cast<size_t>(max_idx - min_idx + 1));
            for (INT32 i = min_idx; i <= max_idx; ++i) {
                info.dpi_values.push_back(kWindowsDpiScales[static_cast<size_t>(i)]);
            }
        }
    }

    // 2. HDR (prefer type = 15 GET_ADVANCED_COLOR_INFO_2, fallback to type = 9)
    {
        const HdrQueryState hdr_state = QueryPathHdrState(path);
        info.hdr_supported = hdr_state.supported;
        info.hdr_enabled = hdr_state.enabled;
    }

    // 3. Dynamic Refresh Rate (DRR) based on current selected refresh rate & hardware VRR state
    if (ccd.virtual_rr_aware) {
        const uint32_t physical_hz = GetTargetPhysicalHz(path, ccd.modes);
        const uint32_t path_rr_hz = RationalToRoundedHz(path.targetInfo.refreshRate);
        const uint32_t gdi_hz = has_cur_dm ? cur_dm.dmDisplayFrequency : 0u;

        if ((path.flags & kDisplayConfigPathBoostRefreshRate) != 0u) {
            const uint32_t cur_phys = (physical_hz > 0u) ? physical_hz : gdi_hz;
            info.drr_supported = true;
            info.drr_enabled = true;
            info.drr_physical_hz = cur_phys;
            info.drr_virtual_hz =
                (path_rr_hz > 0u) ? path_rr_hz : (cur_phys >= kMinDrrPhysicalHz ? 60u : 0u);
        } else {
            const uint32_t selected_hz = (path_rr_hz > 0u) ? path_rr_hz : gdi_hz;
            info.drr_physical_hz = selected_hz;
            if (const auto cand =
                    FindValidatedDrrCandidateForCurrentMode(ccd, path_idx, selected_hz);
                cand.has_value()) {
                info.drr_supported = true;
                info.drr_enabled = false;
                info.drr_virtual_hz = cand->rounded_hz;
                info.drr_physical_hz = (physical_hz > 0u) ? physical_hz : selected_hz;
            }
        }
    }

    return info;
}

bool SetDisplayDpiScale(std::wstring_view gdi_device_name, uint32_t target_dpi_percent) {
    if (gdi_device_name.empty()) {
        return false;
    }

    INT32 target_idx = -1;
    for (size_t i = 0; i < kWindowsDpiScales.size(); ++i) {
        if (kWindowsDpiScales[i] == target_dpi_percent) {
            target_idx = static_cast<INT32>(i);
            break;
        }
    }
    if (target_idx < 0) {
        return false;
    }

    ActiveCcdConfig ccd{};
    if (!QueryActiveCcdConfig(false, ccd)) {
        return false;
    }
    const auto path_idx_opt = FindPathIndexByGdiDeviceName(ccd.paths, gdi_device_name);
    if (!path_idx_opt.has_value()) {
        return false;
    }
    const auto& path = ccd.paths[*path_idx_opt];

    DisplayConfigSourceDpiScaleGet dpi_get{};
    dpi_get.header.type =
        static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigDeviceInfoGetDpiScale);
    dpi_get.header.size = sizeof(dpi_get);
    dpi_get.header.adapterId = path.sourceInfo.adapterId;
    dpi_get.header.id = path.sourceInfo.id;
    if (::DisplayConfigGetDeviceInfo(&dpi_get.header) != ERROR_SUCCESS) {
        return false;
    }

    const INT32 max_table_idx = static_cast<INT32>(kWindowsDpiScales.size() - 1u);
    const INT32 rec_idx = std::clamp<INT32>(-dpi_get.minScaleRel, 0, max_table_idx);
    const INT32 min_idx = std::clamp<INT32>(rec_idx + dpi_get.minScaleRel, 0, max_table_idx);
    const INT32 max_idx = std::clamp<INT32>(rec_idx + dpi_get.maxScaleRel, min_idx, max_table_idx);
    if (target_idx < min_idx || target_idx > max_idx) {
        return false;
    }

    DisplayConfigSourceDpiScaleSet dpi_set{};
    dpi_set.header.type =
        static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigDeviceInfoSetDpiScale);
    dpi_set.header.size = sizeof(dpi_set);
    dpi_set.header.adapterId = path.sourceInfo.adapterId;
    dpi_set.header.id = path.sourceInfo.id;
    dpi_set.scaleRel = target_idx - rec_idx;
    return ::DisplayConfigSetDeviceInfo(&dpi_set.header) == ERROR_SUCCESS;
}

bool SetDisplayHdrEnabled(std::wstring_view gdi_device_name, bool enabled) {
    if (gdi_device_name.empty()) {
        return false;
    }

    ActiveCcdConfig ccd{};
    if (!QueryActiveCcdConfig(false, ccd)) {
        return false;
    }
    const auto path_idx_opt = FindPathIndexByGdiDeviceName(ccd.paths, gdi_device_name);
    if (!path_idx_opt.has_value()) {
        return false;
    }
    const auto& path = ccd.paths[*path_idx_opt];
    const HdrQueryState hdr_state = QueryPathHdrState(path);
    if (!hdr_state.supported) {
        return false;
    }
    if (hdr_state.enabled == enabled) {
        return true;
    }

    if (hdr_state.used_v2) {
        DisplayConfigSetHdrStateLocal hdr_set{};
        hdr_set.header.type =
            static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigDeviceInfoSetHdrState);
        hdr_set.header.size = sizeof(hdr_set);
        hdr_set.header.adapterId = path.targetInfo.adapterId;
        hdr_set.header.id = path.targetInfo.id;
        hdr_set.value = enabled ? 1u : 0u;
        return ::DisplayConfigSetDeviceInfo(&hdr_set.header) == ERROR_SUCCESS;
    }

    DisplayConfigSetAdvancedColorStateLocal adv_set{};
    adv_set.header.type =
        static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigDeviceInfoSetAdvancedColorState);
    adv_set.header.size = sizeof(adv_set);
    adv_set.header.adapterId = path.targetInfo.adapterId;
    adv_set.header.id = path.targetInfo.id;
    adv_set.value = enabled ? 1u : 0u;
    return ::DisplayConfigSetDeviceInfo(&adv_set.header) == ERROR_SUCCESS;
}

bool SetDisplayDrrEnabled(std::wstring_view gdi_device_name, bool enabled) {
    if (gdi_device_name.empty()) {
        return false;
    }

    ActiveCcdConfig ccd{};
    if (!QueryActiveCcdConfig(true, ccd) || !ccd.virtual_rr_aware) {
        return false;
    }
    const auto path_idx_opt = FindPathIndexByGdiDeviceName(ccd.paths, gdi_device_name);
    if (!path_idx_opt.has_value()) {
        return false;
    }
    const size_t path_idx = *path_idx_opt;

    if (enabled) {
        if ((ccd.paths[path_idx].flags & kDisplayConfigPathBoostRefreshRate) != 0u) {
            return true;
        }

        const std::wstring device(gdi_device_name);
        DEVMODEW cur_dm{};
        cur_dm.dmSize = sizeof(cur_dm);
        const uint32_t fallback_hz =
            ::EnumDisplaySettingsExW(device.c_str(), ENUM_CURRENT_SETTINGS, &cur_dm, 0)
                ? cur_dm.dmDisplayFrequency
                : 0u;

        const auto cand = FindValidatedDrrCandidateForCurrentMode(ccd, path_idx, fallback_hz);
        if (!cand.has_value()) {
            return false;
        }

        if (!ValidateOrApplyDrrConfigStrict(
                ccd, path_idx, cand->rational, SDC_APPLY | SDC_SAVE_TO_DATABASE)) {
            return false;
        }

        ActiveCcdConfig verify_ccd{};
        if (QueryActiveCcdConfig(true, verify_ccd) && verify_ccd.virtual_rr_aware) {
            if (const auto verify_idx =
                    FindPathIndexByGdiDeviceName(verify_ccd.paths, gdi_device_name);
                verify_idx.has_value()) {
                return (verify_ccd.paths[*verify_idx].flags &
                        kDisplayConfigPathBoostRefreshRate) != 0u;
            }
        }
        return true;
    }

    // Disable DRR
    auto& path = ccd.paths[path_idx];
    if ((path.flags & kDisplayConfigPathBoostRefreshRate) == 0u) {
        return true;
    }

    path.flags &= ~kDisplayConfigPathBoostRefreshRate;
    const UINT32 target_idx = path.targetInfo.modeInfoIdx;
    if (target_idx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
        target_idx < ccd.modes.size() &&
        ccd.modes[target_idx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET &&
        ccd.modes[target_idx].targetMode.targetVideoSignalInfo.vSyncFreq.Denominator != 0u) {
        path.targetInfo.refreshRate =
            ccd.modes[target_idx].targetMode.targetVideoSignalInfo.vSyncFreq;
    } else {
        path.targetInfo.refreshRate.Numerator = 60000u;
        path.targetInfo.refreshRate.Denominator = 1000u;
    }

    const LONG rc = ::SetDisplayConfig(
        static_cast<UINT32>(ccd.paths.size()),
        ccd.paths.data(),
        static_cast<UINT32>(ccd.modes.size()),
        ccd.modes.data(),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE |
            kSdcVirtualRefreshRateAware | SDC_ALLOW_CHANGES);
    return rc == ERROR_SUCCESS;
}

bool SetDisplayOrientation(
    std::wstring_view gdi_device_name,
    uint32_t new_orientation,
    DEVMODEW* out_prev_mode) {
    if (gdi_device_name.empty() || new_orientation > DMDO_270) {
        return false;
    }

    const std::wstring device(gdi_device_name);
    DEVMODEW cur_dm{};
    cur_dm.dmSize = sizeof(cur_dm);
    if (!::EnumDisplaySettingsExW(device.c_str(), ENUM_CURRENT_SETTINGS, &cur_dm, 0)) {
        return false;
    }

    if (out_prev_mode != nullptr) {
        *out_prev_mode = cur_dm;
    }

    if (cur_dm.dmDisplayOrientation == new_orientation) {
        return true;
    }

    DEVMODEW next_dm = cur_dm;
    if ((cur_dm.dmDisplayOrientation & 1u) != (new_orientation & 1u)) {
        std::swap(next_dm.dmPelsWidth, next_dm.dmPelsHeight);
    }
    next_dm.dmDisplayOrientation = new_orientation;
    next_dm.dmFields |= (DM_DISPLAYORIENTATION | DM_PELSWIDTH | DM_PELSHEIGHT);

    if (::ChangeDisplaySettingsExW(device.c_str(), &next_dm, nullptr, CDS_TEST, nullptr) !=
        DISP_CHANGE_SUCCESSFUL) {
        return false;
    }

    return ::ChangeDisplaySettingsExW(
               device.c_str(), &next_dm, nullptr, CDS_UPDATEREGISTRY, nullptr) ==
           DISP_CHANGE_SUCCESSFUL;
}

bool SetPrimaryDisplay(std::wstring_view gdi_device_name) {
    if (gdi_device_name.empty()) {
        return false;
    }

    ActiveCcdConfig ccd{};
    if (!QueryActiveCcdConfig(false, ccd)) {
        return false;
    }
    const auto path_idx_opt = FindPathIndexByGdiDeviceName(ccd.paths, gdi_device_name);
    if (!path_idx_opt.has_value()) {
        return false;
    }

    const UINT32 src_idx = ccd.paths[*path_idx_opt].sourceInfo.modeInfoIdx;
    if (src_idx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID ||
        src_idx >= ccd.modes.size() ||
        ccd.modes[src_idx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
        return false;
    }

    const LONG origin_x = ccd.modes[src_idx].sourceMode.position.x;
    const LONG origin_y = ccd.modes[src_idx].sourceMode.position.y;
    if (origin_x == 0 && origin_y == 0) {
        return true;
    }

    for (auto& mode : ccd.modes) {
        if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            mode.sourceMode.position.x -= origin_x;
            mode.sourceMode.position.y -= origin_y;
        }
    }

    const LONG rc = ::SetDisplayConfig(
        static_cast<UINT32>(ccd.paths.size()),
        ccd.paths.data(),
        static_cast<UINT32>(ccd.modes.size()),
        ccd.modes.data(),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
    return rc == ERROR_SUCCESS;
}

// ============================================================================
// (B) Power Performance Mode & Timeouts
// ============================================================================

PowerSettingsSnapshot QueryPowerSettings() {
    PowerSettingsSnapshot snap{};

    bool currently_on_battery = false;
    SYSTEM_POWER_STATUS sps{};
    if (::GetSystemPowerStatus(&sps) != FALSE) {
        snap.has_battery =
            (sps.BatteryFlag != 128u && sps.BatteryFlag != 255u && (sps.BatteryFlag & 128u) == 0u);
        currently_on_battery = snap.has_battery && (sps.ACLineStatus == 0u);
    }

    const auto& api = GetPowerOverlayApi();
    if (snap.has_battery) {
        if (api.get_user_ac != nullptr && api.get_user_dc != nullptr &&
            api.set_user_ac != nullptr && api.set_user_dc != nullptr) {
            GUID ac_guid{};
            GUID dc_guid{};
            if (api.get_user_ac(&ac_guid) == ERROR_SUCCESS &&
                api.get_user_dc(&dc_guid) == ERROR_SUCCESS) {
                snap.overlay_supported = true;
                snap.split_mode_supported = true;
                snap.ac_mode = PowerModeFromOverlayGuid(ac_guid);
                snap.dc_mode = PowerModeFromOverlayGuid(dc_guid);
                snap.mode = currently_on_battery ? snap.dc_mode : snap.ac_mode;
            }
        }
    } else if (api.get_user_ac != nullptr && api.set_user_ac != nullptr) {
        GUID ac_guid{};
        if (api.get_user_ac(&ac_guid) == ERROR_SUCCESS) {
            snap.overlay_supported = true;
            snap.ac_mode = PowerModeFromOverlayGuid(ac_guid);
            snap.dc_mode = snap.ac_mode;
            snap.mode = snap.ac_mode;
        }
    }

    if (!snap.overlay_supported && api.set_active != nullptr &&
        (api.get_effective != nullptr || api.get_actual != nullptr)) {
        GUID overlay_guid{};
        DWORD rc = ERROR_CALL_NOT_IMPLEMENTED;
        if (api.get_effective != nullptr) {
            rc = api.get_effective(&overlay_guid);
        }
        if (rc != ERROR_SUCCESS && api.get_actual != nullptr) {
            rc = api.get_actual(&overlay_guid);
        }
        if (rc == ERROR_SUCCESS) {
            snap.overlay_supported = true;
            snap.mode = PowerModeFromOverlayGuid(overlay_guid);
            snap.ac_mode = snap.mode;
            snap.dc_mode = snap.mode;
        }
    }

    GUID* active_scheme = nullptr;
    if (::PowerGetActiveScheme(nullptr, &active_scheme) == ERROR_SUCCESS &&
        active_scheme != nullptr) {
        DWORD val = 0;
        if (::PowerReadACValueIndex(
                nullptr, active_scheme, &kGuidVideoSubgroup, &kGuidVideoPowerdownTimeout, &val) ==
            ERROR_SUCCESS) {
            snap.ac_screen_timeout_sec = val;
        }
        if (::PowerReadDCValueIndex(
                nullptr, active_scheme, &kGuidVideoSubgroup, &kGuidVideoPowerdownTimeout, &val) ==
            ERROR_SUCCESS) {
            snap.dc_screen_timeout_sec = val;
        }
        if (::PowerReadACValueIndex(
                nullptr, active_scheme, &kGuidSleepSubgroup, &kGuidStandbyTimeout, &val) ==
            ERROR_SUCCESS) {
            snap.ac_sleep_timeout_sec = val;
        }
        if (::PowerReadDCValueIndex(
                nullptr, active_scheme, &kGuidSleepSubgroup, &kGuidStandbyTimeout, &val) ==
            ERROR_SUCCESS) {
            snap.dc_sleep_timeout_sec = val;
        }
        ::LocalFree(active_scheme);
    }

    return snap;
}

bool SetPowerPerformanceMode(PowerPerformanceMode mode) {
    const auto& api = GetPowerOverlayApi();
    if (api.set_active == nullptr) {
        return false;
    }
    return api.set_active(OverlayGuidFromPowerMode(mode)) == ERROR_SUCCESS;
}

bool SetPowerPerformanceModeForSource(bool on_battery, PowerPerformanceMode mode) {
    const auto& api = GetPowerOverlayApi();
    const GUID* target_guid = OverlayGuidFromPowerMode(mode);
    if (on_battery) {
        if (api.set_user_dc != nullptr) {
            return api.set_user_dc(target_guid) == ERROR_SUCCESS;
        }
    } else {
        if (api.set_user_ac != nullptr) {
            if (api.set_user_ac(target_guid) == ERROR_SUCCESS) {
                return true;
            }
            SYSTEM_POWER_STATUS sps{};
            const bool has_battery = (::GetSystemPowerStatus(&sps) != FALSE) &&
                (sps.BatteryFlag != 128u && sps.BatteryFlag != 255u && (sps.BatteryFlag & 128u) == 0u);
            if (has_battery) {
                return false;
            }
        }
    }
    return SetPowerPerformanceMode(mode);
}

bool SetScreenTimeoutSeconds(bool on_battery, uint32_t seconds) {
    return WritePowerTimeoutSeconds(
        kGuidVideoSubgroup, kGuidVideoPowerdownTimeout, on_battery, seconds);
}

bool SetSleepTimeoutSeconds(bool on_battery, uint32_t seconds) {
    return WritePowerTimeoutSeconds(
        kGuidSleepSubgroup, kGuidStandbyTimeout, on_battery, seconds);
}

} // namespace liteshell::os
