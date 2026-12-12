#include "os/pch.h"
#include "os/system/PowerAndSession.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/services/SystemSettingsService.h"
#include <charconv>

namespace liteshell::os {

namespace {

#ifndef EWX_HYBRID_SHUTDOWN
#define EWX_HYBRID_SHUTDOWN 0x00400000
#endif

#ifndef EWX_BOOTOPTIONS
#define EWX_BOOTOPTIONS 0x01000000
#endif

// Windows 10/11 Official Power Mode Overlay GUID: Best Power Efficiency
constexpr GUID kGuidOverlayBestPowerEfficiency = {
    0x961cc777, 0x2547, 0x4f9d, {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}
};

// Classic Power Saver scheme fallback GUID (GUID_MAX_POWER_SAVINGS)
constexpr GUID kGuidSchemePowerSaver = {
    0xa1841308, 0x3541, 0x4fab, {0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a}
};

using PfnPowerGetActualOverlayScheme = DWORD(WINAPI*)(GUID* ActualOverlayGuid);
using PfnPowerSetActiveOverlayScheme = DWORD(WINAPI*)(const GUID* OverlaySchemeGuid);

struct OverlayPowerApi {
    PfnPowerGetActualOverlayScheme get_actual = nullptr;
    PfnPowerSetActiveOverlayScheme set_active = nullptr;
};

[[nodiscard]] const OverlayPowerApi& GetOverlayPowerApi() noexcept {
    static const OverlayPowerApi s_api = []() noexcept -> OverlayPowerApi {
        OverlayPowerApi api{};
        HMODULE powrprof = ::GetModuleHandleW(L"powrprof.dll");
        if (!powrprof) {
            powrprof = ::LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (powrprof) {
            api.get_actual = reinterpret_cast<PfnPowerGetActualOverlayScheme>(
                ::GetProcAddress(powrprof, "PowerGetActualOverlayScheme"));
            api.set_active = reinterpret_cast<PfnPowerSetActiveOverlayScheme>(
                ::GetProcAddress(powrprof, "PowerSetActiveOverlayScheme"));
        }
        return api;
    }();
    return s_api;
}

struct SavedDisplayRefreshEntry {
    std::wstring device_name;
    std::wstring monitor_id;
    uint32_t refresh_hz = 0;
    bool was_drr = false;
};

struct PowerSaverSnapshotData {
    std::string power_mode_kind{"none"}; // "overlay" | "scheme" | "none"
    std::string power_mode_guid;
    int32_t original_brightness = -1;
    int32_t applied_brightness = -1;
    bool auto_enabled = false;
    std::vector<SavedDisplayRefreshEntry> displays;
};

std::atomic<bool> g_custom_saver_desired{false};
std::atomic<bool> g_custom_saver_applied{false};
std::atomic<bool> g_custom_saver_auto_enabled{false};
std::atomic<bool> g_os_energy_saver_known{false};
std::atomic<bool> g_os_energy_saver_active{false};
std::atomic<bool> g_os_power_saving_known{false};
std::atomic<bool> g_os_power_saving_active{false};
std::atomic<uint64_t> g_client_anim_cache_tick_ms{0};
std::atomic<bool> g_client_anim_cached_enabled{true};
std::atomic<uint64_t> g_power_saver_anim_override_epoch{0};
std::atomic<bool> g_power_saver_anim_override_mutated_pref{false};
std::atomic<bool> g_effective_saver_last_active{false};
std::atomic<uint64_t> g_effective_saver_epoch{0};
std::mutex g_custom_saver_mutex;
std::mutex g_auto_saver_policy_mutex;
bool g_auto_policy_has_prev_sample = false;
bool g_auto_policy_prev_plugged_in = true;
bool g_auto_policy_low_batt_suppressed = false;
std::filesystem::path g_saver_snapshot_path;
PowerSaverSnapshotData g_cached_saver_snapshot;
bool g_has_cached_saver_snapshot = false;

[[nodiscard]] std::string_view TrimAsciiView(std::string_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::string EscapeTomlBasicString(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 8);
    for (char ch : raw) {
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '"') {
            out += "\\\"";
        } else if (static_cast<unsigned char>(ch) >= 0x20u) {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] std::string UnescapeTomlBasicString(std::string_view val) {
    val = TrimAsciiView(val);
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
        val.remove_prefix(1);
        val.remove_suffix(1);
        std::string out;
        out.reserve(val.size());
        for (size_t i = 0; i < val.size(); ++i) {
            if (val[i] == '\\' && i + 1 < val.size()) {
                out.push_back(val[++i]);
            } else {
                out.push_back(val[i]);
            }
        }
        return out;
    }
    return std::string(val);
}

[[nodiscard]] bool ParseTomlInt32(std::string_view sv, int32_t& out_val) noexcept {
    sv = TrimAsciiView(sv);
    if (sv.empty()) {
        return false;
    }
    int64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return false;
    }
    out_val = static_cast<int32_t>(std::clamp<int64_t>(parsed, -1, 10000));
    return true;
}

[[nodiscard]] std::string FormatGuidAscii(const GUID& g) {
    return std::format(
        "{{{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}}}",
        g.Data1,
        g.Data2,
        g.Data3,
        g.Data4[0],
        g.Data4[1],
        g.Data4[2],
        g.Data4[3],
        g.Data4[4],
        g.Data4[5],
        g.Data4[6],
        g.Data4[7]);
}

[[nodiscard]] bool ParseGuidAscii(std::string_view sv, GUID& out_guid) noexcept {
    sv = TrimAsciiView(sv);
    if (sv.size() < 36 || sv.size() > 64) {
        return false;
    }
    std::wstring wide;
    if (sv.front() != '{') {
        wide.push_back(L'{');
    }
    for (char ch : sv) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    if (wide.back() != L'}') {
        wide.push_back(L'}');
    }
    return ::IIDFromString(wide.c_str(), &out_guid) == S_OK;
}

[[nodiscard]] std::string SerializePowerSaverSnapshot(const PowerSaverSnapshotData& snap) {
    std::string out;
    out.reserve(256 + snap.displays.size() * 128);
    out += "version = 1\n";
    out += "power_mode_kind = \"" + EscapeTomlBasicString(snap.power_mode_kind) + "\"\n";
    out += "power_mode_guid = \"" + EscapeTomlBasicString(snap.power_mode_guid) + "\"\n";
    out += "original_brightness = " + std::to_string(snap.original_brightness) + "\n";
    out += "applied_brightness = " + std::to_string(snap.applied_brightness) + "\n";
    out += "auto_enabled = " + std::string(snap.auto_enabled ? "true" : "false") + "\n";

    for (const auto& disp : snap.displays) {
        if (disp.device_name.empty() || (disp.refresh_hz == 0 && !disp.was_drr)) {
            continue;
        }
        out += "\n[[displays]]\n";
        out += "device = \"" + EscapeTomlBasicString(FileSystemUtils::WideToUtf8(disp.device_name)) + "\"\n";
        out += "monitor_id = \"" + EscapeTomlBasicString(FileSystemUtils::WideToUtf8(disp.monitor_id)) + "\"\n";
        out += "refresh_hz = " + std::to_string(disp.refresh_hz) + "\n";
        out += "was_drr = " + std::string(disp.was_drr ? "true" : "false") + "\n";
    }
    return out;
}

[[nodiscard]] bool ParsePowerSaverSnapshot(std::string_view utf8, PowerSaverSnapshotData& out_snap) {
    out_snap = {};
    bool has_version = false;
    bool in_display_block = false;
    SavedDisplayRefreshEntry cur_disp{};

    auto flush_display = [&]() {
        if (in_display_block && !cur_disp.device_name.empty() &&
            (cur_disp.refresh_hz > 0 || cur_disp.was_drr) &&
            out_snap.displays.size() < 16) {
            out_snap.displays.push_back(std::move(cur_disp));
        }
        cur_disp = {};
    };

    size_t pos = 0;
    while (pos < utf8.size()) {
        size_t eol = utf8.find('\n', pos);
        if (eol == std::string_view::npos) {
            eol = utf8.size();
        }
        std::string_view line = TrimAsciiView(utf8.substr(pos, eol - pos));
        pos = eol + 1;

        if (line.empty() || line.front() == '#') {
            continue;
        }
        if (line == "[[displays]]") {
            flush_display();
            in_display_block = true;
            continue;
        }
        if (line.front() == '[') {
            flush_display();
            in_display_block = false;
            continue;
        }

        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = TrimAsciiView(line.substr(0, eq));
        const std::string_view raw_val = TrimAsciiView(line.substr(eq + 1));

        if (!in_display_block) {
            int32_t iv = 0;
            if (key == "version" && ParseTomlInt32(raw_val, iv) && iv == 1) {
                has_version = true;
            } else if (key == "power_mode_kind") {
                out_snap.power_mode_kind = UnescapeTomlBasicString(raw_val);
            } else if (key == "power_mode_guid") {
                out_snap.power_mode_guid = UnescapeTomlBasicString(raw_val);
            } else if (key == "original_brightness" && ParseTomlInt32(raw_val, iv)) {
                out_snap.original_brightness = std::clamp(iv, -1, 100);
            } else if (key == "applied_brightness" && ParseTomlInt32(raw_val, iv)) {
                out_snap.applied_brightness = std::clamp(iv, -1, 100);
            } else if (key == "auto_enabled") {
                out_snap.auto_enabled = (raw_val == "true");
            }
        } else {
            int32_t iv = 0;
            if (key == "device") {
                cur_disp.device_name = FileSystemUtils::Utf8ToWide(UnescapeTomlBasicString(raw_val));
            } else if (key == "monitor_id") {
                cur_disp.monitor_id = FileSystemUtils::Utf8ToWide(UnescapeTomlBasicString(raw_val));
            } else if (key == "refresh_hz" && ParseTomlInt32(raw_val, iv) && iv >= 24 && iv <= 1000) {
                cur_disp.refresh_hz = static_cast<uint32_t>(iv);
            } else if (key == "was_drr") {
                cur_disp.was_drr = (raw_val == "true" || raw_val == "1");
            }
        }
    }
    flush_display();
    return has_version;
}

void DeleteSnapshotFileSafe(const std::filesystem::path& snapshot_path) noexcept {
    if (snapshot_path.empty()) {
        return;
    }
    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(snapshot_path.wstring());
    (void)::DeleteFileW(ext_path.c_str());
    const std::wstring tmp_path = ext_path + L".tmp";
    (void)::DeleteFileW(tmp_path.c_str());
}

[[nodiscard]] std::wstring QueryPrimaryMonitorHardwareId(const wchar_t* gdi_device_name) {
    if (gdi_device_name == nullptr || gdi_device_name[0] == L'\0') {
        return {};
    }
    DISPLAY_DEVICEW mon_dd{};
    mon_dd.cb = sizeof(mon_dd);
    if (::EnumDisplayDevicesW(gdi_device_name, 0, &mon_dd, 0) != FALSE && mon_dd.DeviceID[0] != L'\0') {
        return std::wstring(mon_dd.DeviceID);
    }
    return {};
}

[[nodiscard]] std::wstring ResolveLiveGdiDeviceName(const SavedDisplayRefreshEntry& entry) {
    if (!entry.monitor_id.empty()) {
        for (DWORD idx = 0; idx < 32; ++idx) {
            DISPLAY_DEVICEW dd{};
            dd.cb = sizeof(dd);
            if (!::EnumDisplayDevicesW(nullptr, idx, &dd, 0)) {
                break;
            }
            if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0 ||
                (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0) {
                continue;
            }
            if (QueryPrimaryMonitorHardwareId(dd.DeviceName) == entry.monitor_id) {
                return std::wstring(dd.DeviceName);
            }
        }
    }
    return entry.device_name;
}

[[nodiscard]] bool FindTestableRefreshMode(
    const wchar_t* gdi_device_name,
    const DEVMODEW& current_dm,
    DWORD target_hz,
    DEVMODEW& out_dm) noexcept {
    if (gdi_device_name == nullptr || gdi_device_name[0] == L'\0' || target_hz == 0) {
        return false;
    }

    DWORD best_freq = 0;
    int32_t best_diff = 9999;

    for (DWORD mode_idx = 0; mode_idx < 2048; ++mode_idx) {
        DEVMODEW cand{};
        cand.dmSize = sizeof(cand);
        if (!::EnumDisplaySettingsExW(gdi_device_name, mode_idx, &cand, 0)) {
            break;
        }
        if (cand.dmPelsWidth != current_dm.dmPelsWidth ||
            cand.dmPelsHeight != current_dm.dmPelsHeight ||
            cand.dmBitsPerPel != current_dm.dmBitsPerPel ||
            cand.dmDisplayOrientation != current_dm.dmDisplayOrientation ||
            cand.dmDisplayFlags != current_dm.dmDisplayFlags) {
            continue;
        }
        const int32_t diff = std::abs(
            static_cast<int32_t>(cand.dmDisplayFrequency) - static_cast<int32_t>(target_hz));
        if (diff <= 1 && diff < best_diff) {
            best_diff = diff;
            best_freq = cand.dmDisplayFrequency;
            if (diff == 0) {
                break;
            }
        }
    }

    if (best_freq == 0) {
        return false;
    }

    DEVMODEW test_dm = current_dm;
    test_dm.dmDisplayFrequency = best_freq;
    test_dm.dmFields |= DM_DISPLAYFREQUENCY;
    if (::ChangeDisplaySettingsExW(gdi_device_name, &test_dm, nullptr, CDS_TEST, nullptr) !=
        DISP_CHANGE_SUCCESSFUL) {
        return false;
    }

    out_dm = test_dm;
    return true;
}

void ApplyPowerSaverModeFromKind(std::string_view kind) noexcept {
    const auto& overlay_api = GetOverlayPowerApi();
    if (kind == "overlay") {
        if (overlay_api.set_active != nullptr) {
            (void)overlay_api.set_active(&kGuidOverlayBestPowerEfficiency);
        }
    } else if (kind == "scheme") {
        (void)::PowerSetActiveScheme(nullptr, &kGuidSchemePowerSaver);
    }
}

void RestorePowerModeFromSnapshot(const PowerSaverSnapshotData& snap) noexcept {
    GUID guid{};
    if (!ParseGuidAscii(snap.power_mode_guid, guid)) {
        return;
    }
    const auto& overlay_api = GetOverlayPowerApi();
    if (snap.power_mode_kind == "overlay") {
        if (overlay_api.get_actual != nullptr && overlay_api.set_active != nullptr) {
            // Only restore if the user did not manually switch away from Best Power Efficiency
            // while Power Saver was active.
            GUID cur_overlay{};
            if (overlay_api.get_actual(&cur_overlay) == ERROR_SUCCESS &&
                ::IsEqualGUID(cur_overlay, kGuidOverlayBestPowerEfficiency) != FALSE) {
                (void)overlay_api.set_active(&guid);
            }
        }
    } else if (snap.power_mode_kind == "scheme") {
        GUID* active_scheme = nullptr;
        const bool still_on_saver_scheme =
            (::PowerGetActiveScheme(nullptr, &active_scheme) == ERROR_SUCCESS &&
             active_scheme != nullptr &&
             ::IsEqualGUID(*active_scheme, kGuidSchemePowerSaver) != FALSE);
        if (active_scheme != nullptr) {
            ::LocalFree(active_scheme);
        }
        if (still_on_saver_scheme) {
            (void)::PowerSetActiveScheme(nullptr, &guid);
        }
    }
}

// Undocumented shell32.dll #261 fallback: SHGetUserPicturePathEx
using SHGetUserPicturePathExFn = HRESULT(WINAPI*)(
    LPCWSTR pszUsername,
    DWORD dwFlags,
    LPCWSTR pwszDesiredSrcExt,
    LPWSTR pwszPicPath,
    UINT picPathLen,
    LPWSTR pwszSrcPath,
    UINT srcLen);

SHGetUserPicturePathExFn GetSHGetUserPicturePathExFn() noexcept {
    static const auto fn = []() noexcept -> SHGetUserPicturePathExFn {
        HMODULE shell32 = ::GetModuleHandleW(L"shell32.dll");
        if (!shell32) {
            shell32 = ::LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (!shell32) {
            return nullptr;
        }
        return reinterpret_cast<SHGetUserPicturePathExFn>(
            ::GetProcAddress(shell32, MAKEINTRESOURCEA(261)));
    }();
    return fn;
}

[[nodiscard]] bool FileExistsNonEmpty(const std::filesystem::path& p) noexcept {
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec) &&
           std::filesystem::file_size(p, ec) > 0;
}

} // namespace

BatteryStatusSnapshot PowerAndSession::QueryBatteryStatus() noexcept {
    SYSTEM_POWER_STATUS sps{};
    if (!::GetSystemPowerStatus(&sps)) {
        return {};
    }
    if ((sps.BatteryFlag & 128u) != 0u || sps.BatteryFlag == 255u) {
        return {};
    }

    SYSTEM_BATTERY_STATE sbs{};
    const bool sbs_ok =
        (::CallNtPowerInformation(
             SystemBatteryState,
             nullptr,
             0,
             &sbs,
             static_cast<ULONG>(sizeof(sbs))) == 0);
    if (sbs_ok && !sbs.BatteryPresent && sps.BatteryLifePercent == 255u) {
        return {};
    }

    BatteryStatusSnapshot out{};
    out.has_battery = true;

    if (sps.ACLineStatus == 1u) {
        out.ac_online = true;
    } else if (sps.ACLineStatus == 255u && sbs_ok) {
        out.ac_online = (sbs.AcOnLine != FALSE);
    } else {
        out.ac_online = false;
    }

    if (sps.BatteryLifePercent <= 100u) {
        out.percent = sps.BatteryLifePercent;
    } else if (sbs_ok && sbs.MaxCapacity > 0u) {
        const uint64_t pct =
            (static_cast<uint64_t>(sbs.RemainingCapacity) * 100ULL + sbs.MaxCapacity / 2ULL) /
            static_cast<uint64_t>(sbs.MaxCapacity);
        out.percent = static_cast<uint8_t>(std::clamp<uint64_t>(pct, 0ULL, 100ULL));
    } else {
        out.percent = 100u;
    }

    const bool sps_charging = ((sps.BatteryFlag & 8u) != 0u);
    if (!out.ac_online && (!sbs_ok || sbs.AcOnLine == FALSE)) {
        out.is_charging = false;
    } else if (sbs_ok && sbs.BatteryPresent) {
        out.is_charging = (sbs.Charging != FALSE) || sps_charging;
        if (out.percent >= 100u && sbs.Rate <= 0 && !sps_charging) {
            out.is_charging = false;
        }
    } else {
        out.is_charging = out.ac_online && sps_charging;
    }

    if (out.is_charging) {
        out.ac_online = true;
    }

    const bool on_dc = !out.ac_online && !out.is_charging;
    const bool os_saver = IsOsPowerSaverActive() || (on_dc && (sps.SystemStatusFlag == 1u));
    out.battery_saver = IsCustomPowerSaverActive() || os_saver;
    out.is_critical = on_dc && (out.percent <= 10u || (sps.BatteryFlag & 4u) != 0u);
    out.is_low = on_dc && (out.is_critical || out.percent <= 20u || (sps.BatteryFlag & 2u) != 0u);

    if (out.is_charging) {
        out.visual_state = BatteryVisualState::Charging;
    } else if (out.ac_online) {
        out.visual_state = (out.percent >= 99u)
                               ? BatteryVisualState::PluggedInFull
                               : BatteryVisualState::PluggedInNotCharging;
    } else if (out.is_critical) {
        out.visual_state = BatteryVisualState::DischargingCritical;
    } else if (out.battery_saver) {
        out.visual_state = BatteryVisualState::DischargingSaver;
    } else if (out.is_low) {
        out.visual_state = BatteryVisualState::DischargingLow;
    } else {
        out.visual_state = BatteryVisualState::DischargingNormal;
    }

    return out;
}

std::wstring PowerAndSession::FormatBatteryStatusTooltip(
    const BatteryStatusSnapshot& snapshot,
    Language lang) {
    if (!snapshot.has_battery || snapshot.visual_state == BatteryVisualState::NoBattery) {
        return {};
    }

    const bool en = (lang == Language::EnUS);
    const uint32_t pct = (std::min<uint32_t>)(100u, snapshot.percent);
    auto finalize_zh = [lang](std::wstring text) -> std::wstring {
        return (lang == Language::ZhTW) ? I18n::ToTraditionalUiString(std::move(text)) : text;
    };

    switch (snapshot.visual_state) {
        case BatteryVisualState::Charging:
            if (snapshot.battery_saver) {
                return en ? std::format(L"{}% · Charging · Energy saver", pct)
                          : finalize_zh(std::format(L"{}% · 正在充电 · 节电", pct));
            }
            return en ? std::format(L"{}% · Charging", pct)
                      : finalize_zh(std::format(L"{}% · 正在充电", pct));

        case BatteryVisualState::PluggedInFull:
            if (snapshot.battery_saver) {
                return en ? std::format(L"{}% · Fully charged · Energy saver", pct)
                          : finalize_zh(std::format(L"{}% · 已充满 · 节电", pct));
            }
            return en ? std::format(L"{}% · Fully charged", pct)
                      : finalize_zh(std::format(L"{}% · 已充满", pct));

        case BatteryVisualState::PluggedInNotCharging:
            if (snapshot.battery_saver) {
                return en ? std::format(L"{}% · Plugged in · Energy saver", pct)
                          : finalize_zh(std::format(L"{}% · 已接通电源 · 节电", pct));
            }
            return en ? std::format(L"{}% · Plugged in, not charging", pct)
                      : finalize_zh(std::format(L"{}% · 已接通电源，未充电", pct));

        case BatteryVisualState::DischargingCritical:
            if (snapshot.battery_saver) {
                return en ? std::format(L"{}% · Critically low · Energy saver", pct)
                          : finalize_zh(std::format(L"{}% · 电量严重不足 · 节电", pct));
            }
            return en ? std::format(L"{}% · Critically low", pct)
                      : finalize_zh(std::format(L"{}% · 电量严重不足", pct));

        case BatteryVisualState::DischargingSaver:
            if (snapshot.is_low) {
                return en ? std::format(L"{}% · Low battery · Energy saver", pct)
                          : finalize_zh(std::format(L"{}% · 电量不足 · 节电", pct));
            }
            return en ? std::format(L"{}% · Energy saver", pct)
                      : finalize_zh(std::format(L"{}% · 节电模式", pct));

        case BatteryVisualState::DischargingLow:
            return en ? std::format(L"{}% · Low battery", pct)
                      : finalize_zh(std::format(L"{}% · 电量不足", pct));

        case BatteryVisualState::DischargingNormal:
        case BatteryVisualState::NoBattery:
        default:
            return en ? std::format(L"{}% · On battery", pct)
                      : finalize_zh(std::format(L"{}% · 使用电池", pct));
    }
}

bool PowerAndSession::InitializeCustomPowerSaverState(
    const std::filesystem::path& state_dir) noexcept {
    std::lock_guard lock(g_custom_saver_mutex);
    const std::filesystem::path resolved_dir =
        state_dir.empty()
            ? (FileSystemUtils::ResolveLocalStateRootDirectory() / L"state")
            : state_dir;
    g_saver_snapshot_path = resolved_dir / L"power_saver_state.toml";

    std::string raw_utf8;
    PowerSaverSnapshotData parsed{};
    if (FileSystemUtils::ReadTextFileUtf8(g_saver_snapshot_path, raw_utf8) &&
        ParsePowerSaverSnapshot(raw_utf8, parsed)) {
        g_cached_saver_snapshot = std::move(parsed);
        g_has_cached_saver_snapshot = true;
        g_custom_saver_auto_enabled.store(g_cached_saver_snapshot.auto_enabled, std::memory_order_release);
        g_custom_saver_desired.store(true, std::memory_order_release);
        g_custom_saver_applied.store(true, std::memory_order_release);
        (void)IsEffectivePowerSaverActive();
        return true;
    }

    g_cached_saver_snapshot = {};
    g_has_cached_saver_snapshot = false;
    g_custom_saver_auto_enabled.store(false, std::memory_order_release);
    g_custom_saver_desired.store(false, std::memory_order_release);
    g_custom_saver_applied.store(false, std::memory_order_release);
    (void)IsEffectivePowerSaverActive();
    return false;
}

void PowerAndSession::ReapplyPersistedPowerSaverOnWorker() noexcept {
    std::lock_guard lock(g_custom_saver_mutex);
    if (!g_custom_saver_desired.load(std::memory_order_acquire) || !g_has_cached_saver_snapshot) {
        return;
    }

    ApplyPowerSaverModeFromKind(g_cached_saver_snapshot.power_mode_kind);

    for (const auto& entry : g_cached_saver_snapshot.displays) {
        const std::wstring live_dev = ResolveLiveGdiDeviceName(entry);
        if (live_dev.empty()) {
            continue;
        }
        const DisplayAdvancedInfo live_adv = QueryDisplayAdvancedInfo(live_dev);
        if (!live_adv.is_internal) {
            continue;
        }
        if (entry.was_drr && live_adv.drr_enabled) {
            (void)SetDisplayDrrEnabled(live_dev, false);
        }
        DEVMODEW cur_dm{};
        cur_dm.dmSize = sizeof(cur_dm);
        if (!::EnumDisplaySettingsExW(live_dev.c_str(), ENUM_CURRENT_SETTINGS, &cur_dm, 0)) {
            continue;
        }
        if (cur_dm.dmDisplayFrequency > 62u) {
            DEVMODEW target_dm{};
            if (FindTestableRefreshMode(live_dev.c_str(), cur_dm, 60u, target_dm)) {
                (void)::ChangeDisplaySettingsExW(live_dev.c_str(), &target_dm, nullptr, 0, nullptr);
            }
        }
    }
}

bool PowerAndSession::IsCustomPowerSaverActive() noexcept {
    return g_custom_saver_desired.load(std::memory_order_acquire);
}

void PowerAndSession::SetCustomPowerSaverDesired(bool enabled) noexcept {
    g_custom_saver_desired.store(enabled, std::memory_order_release);
    if (!enabled) {
        g_custom_saver_auto_enabled.store(false, std::memory_order_release);
    }
    (void)IsEffectivePowerSaverActive();
}

void PowerAndSession::ResetAutoPowerSaverPolicyState() noexcept {
    std::lock_guard lock(g_auto_saver_policy_mutex);
    g_auto_policy_has_prev_sample = false;
    g_auto_policy_prev_plugged_in = true;
    g_auto_policy_low_batt_suppressed = false;
    g_custom_saver_auto_enabled.store(false, std::memory_order_release);
}

bool PowerAndSession::WasCustomPowerSaverAutoEnabled() noexcept {
    return g_custom_saver_auto_enabled.load(std::memory_order_acquire);
}

void PowerAndSession::NotifyManualCustomPowerSaverToggle(
    bool enabled,
    const BatteryStatusSnapshot& battery,
    uint32_t threshold_percent) noexcept {
    std::lock_guard lock(g_auto_saver_policy_mutex);
    g_custom_saver_auto_enabled.store(false, std::memory_order_release);
    if (!battery.has_battery) {
        g_auto_policy_low_batt_suppressed = false;
        return;
    }
    const bool is_plugged_in = battery.ac_online || battery.is_charging;
    g_auto_policy_has_prev_sample = true;
    g_auto_policy_prev_plugged_in = is_plugged_in;

    const uint32_t clamped_threshold = (std::min<uint32_t>)(100u, threshold_percent);
    if (!enabled && !is_plugged_in && clamped_threshold > 0u &&
        static_cast<uint32_t>(battery.percent) <= clamped_threshold) {
        // User explicitly dismissed power saver while below threshold on battery:
        // do not re-enable automatically until plugged in, charged above threshold, or threshold changed.
        g_auto_policy_low_batt_suppressed = true;
    } else {
        g_auto_policy_low_batt_suppressed = false;
    }
}

PowerAndSession::AutoPowerSaverDecision PowerAndSession::EvaluateAutoPowerSaverTransition(
    const BatteryStatusSnapshot& battery,
    uint32_t threshold_percent,
    bool auto_disable_on_ac,
    bool is_threshold_change) noexcept {
    AutoPowerSaverDecision decision{};
    if (!battery.has_battery) {
        return decision;
    }

    std::lock_guard lock(g_auto_saver_policy_mutex);
    const bool is_plugged_in = battery.ac_online || battery.is_charging;
    const bool on_dc = !is_plugged_in;
    const uint32_t pct = (std::min<uint32_t>)(100u, static_cast<uint32_t>(battery.percent));
    const uint32_t clamped_threshold = (std::min<uint32_t>)(100u, threshold_percent);
    const bool custom_active = IsCustomPowerSaverActive();

    const bool was_known = g_auto_policy_has_prev_sample;
    const bool transitioned_dc_to_ac = was_known && !g_auto_policy_prev_plugged_in && is_plugged_in;
    const bool transitioned_ac_to_dc = was_known && g_auto_policy_prev_plugged_in && on_dc;
    g_auto_policy_has_prev_sample = true;
    g_auto_policy_prev_plugged_in = is_plugged_in;

    if (is_plugged_in || transitioned_ac_to_dc || clamped_threshold == 0u ||
        pct > clamped_threshold || is_threshold_change) {
        g_auto_policy_low_batt_suppressed = false;
    }

    if (is_plugged_in) {
        if (auto_disable_on_ac && custom_active) {
            const bool should_turn_off =
                transitioned_dc_to_ac ||
                (!was_known && g_custom_saver_auto_enabled.load(std::memory_order_acquire));
            if (should_turn_off) {
                g_custom_saver_auto_enabled.store(false, std::memory_order_release);
                decision.should_change = true;
                decision.target_enable = false;
            }
        }
        return decision;
    }

    // Discharging on battery
    if (clamped_threshold > 0u && pct <= clamped_threshold) {
        if (!custom_active && !g_auto_policy_low_batt_suppressed) {
            g_custom_saver_auto_enabled.store(true, std::memory_order_release);
            decision.should_change = true;
            decision.target_enable = true;
        }
        return decision;
    }

    if (is_threshold_change && custom_active &&
        g_custom_saver_auto_enabled.load(std::memory_order_acquire) &&
        (clamped_threshold == 0u || pct > clamped_threshold)) {
        g_custom_saver_auto_enabled.store(false, std::memory_order_release);
        decision.should_change = true;
        decision.target_enable = false;
    }
    return decision;
}

void PowerAndSession::UpdateOsEnergySaverStatus(bool active) noexcept {
    g_os_energy_saver_active.store(active, std::memory_order_release);
    g_os_energy_saver_known.store(true, std::memory_order_release);
    (void)IsEffectivePowerSaverActive();
}

void PowerAndSession::UpdateOsPowerSavingStatus(bool active) noexcept {
    g_os_power_saving_active.store(active, std::memory_order_release);
    g_os_power_saving_known.store(true, std::memory_order_release);
    (void)IsEffectivePowerSaverActive();
}

void PowerAndSession::RefreshOsPowerSaverFallback() noexcept {
    if (!g_os_energy_saver_known.load(std::memory_order_acquire) &&
        !g_os_power_saving_known.load(std::memory_order_acquire)) {
        (void)IsEffectivePowerSaverActive();
    }
}

bool PowerAndSession::IsOsPowerSaverActive() noexcept {
    const bool energy_known = g_os_energy_saver_known.load(std::memory_order_acquire);
    const bool legacy_known = g_os_power_saving_known.load(std::memory_order_acquire);
    if (energy_known || legacy_known) {
        const bool energy_active =
            energy_known && g_os_energy_saver_active.load(std::memory_order_acquire);
        const bool legacy_active =
            legacy_known && g_os_power_saving_active.load(std::memory_order_acquire);
        return energy_active || legacy_active;
    }
    SYSTEM_POWER_STATUS sps{};
    return (::GetSystemPowerStatus(&sps) != FALSE) && (sps.SystemStatusFlag == 1u);
}

bool PowerAndSession::IsEffectivePowerSaverActive() noexcept {
    const bool active = IsCustomPowerSaverActive() || IsOsPowerSaverActive();
    const bool prev = g_effective_saver_last_active.exchange(active, std::memory_order_acq_rel);
    if (!prev && active) {
        g_effective_saver_epoch.fetch_add(1u, std::memory_order_acq_rel);
    }
    return active;
}

uint64_t PowerAndSession::GetEffectivePowerSaverEpoch() noexcept {
    (void)IsEffectivePowerSaverActive();
    return g_effective_saver_epoch.load(std::memory_order_acquire);
}

void PowerAndSession::InvalidateSystemUiAnimationCache() noexcept {
    g_client_anim_cache_tick_ms.store(0u, std::memory_order_release);
}

bool PowerAndSession::QuerySystemUiAnimationsPreference() noexcept {
    const uint64_t now = ::GetTickCount64();
    const uint64_t prev = g_client_anim_cache_tick_ms.load(std::memory_order_acquire);
    if (prev == 0u || (now - prev) >= 2000u) {
        BOOL enabled = TRUE;
        if (::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0) != FALSE) {
            g_client_anim_cached_enabled.store(enabled != FALSE, std::memory_order_release);
        }
        g_client_anim_cache_tick_ms.store(now, std::memory_order_release);
    }
    return g_client_anim_cached_enabled.load(std::memory_order_acquire);
}

bool PowerAndSession::IsPowerSaverAnimationsSuppressed() noexcept {
    if (!IsEffectivePowerSaverActive()) {
        return false;
    }
    const uint64_t epoch = GetEffectivePowerSaverEpoch();
    return g_power_saver_anim_override_epoch.load(std::memory_order_acquire) != epoch;
}

bool PowerAndSession::AreSystemUiAnimationsEnabled() noexcept {
    if (IsRemoteDesktopSession()) {
        return false;
    }
    if (IsPowerSaverAnimationsSuppressed()) {
        return false;
    }
    return QuerySystemUiAnimationsPreference();
}

void PowerAndSession::SetPowerSaverAnimationsOverride(
    bool allow_animations,
    bool mutated_system_pref) noexcept {
    if (!allow_animations || !IsEffectivePowerSaverActive()) {
        g_power_saver_anim_override_epoch.store(0u, std::memory_order_release);
        g_power_saver_anim_override_mutated_pref.store(false, std::memory_order_release);
        return;
    }
    const uint64_t epoch = GetEffectivePowerSaverEpoch();
    g_power_saver_anim_override_mutated_pref.store(
        mutated_system_pref,
        std::memory_order_release);
    g_power_saver_anim_override_epoch.store(epoch, std::memory_order_release);
}

bool PowerAndSession::DidPowerSaverAnimationsOverrideMutateSystemPref() noexcept {
    if (!IsEffectivePowerSaverActive()) {
        return false;
    }
    const uint64_t epoch = GetEffectivePowerSaverEpoch();
    if (g_power_saver_anim_override_epoch.load(std::memory_order_acquire) != epoch) {
        return false;
    }
    return g_power_saver_anim_override_mutated_pref.load(std::memory_order_acquire);
}

bool PowerAndSession::SetSystemUiAnimationsPreference(bool enabled) noexcept {
    // Persist to HKCU\Control Panel\Desktop\UserPreferencesMask without SPIF_SENDWININICHANGE
    // (avoids synchronous SendMessageTimeout stalls on hung 3rd-party windows), then notify asynchronously.
    const BOOL ok = ::SystemParametersInfoW(
        SPI_SETCLIENTAREAANIMATION,
        0,
        reinterpret_cast<PVOID>(static_cast<uintptr_t>(enabled ? TRUE : FALSE)),
        SPIF_UPDATEINIFILE);
    if (ok == FALSE) {
        return false;
    }
    g_client_anim_cached_enabled.store(enabled, std::memory_order_release);
    g_client_anim_cache_tick_ms.store(::GetTickCount64(), std::memory_order_release);
    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        SPI_SETCLIENTAREAANIMATION,
        0);
    return true;
}

void PowerAndSession::SyncCustomPowerSaverOnWorker(
    const BrightnessQueryFn& query_brightness,
    const BrightnessApplyFn& apply_brightness) noexcept {
    std::lock_guard lock(g_custom_saver_mutex);
    if (g_saver_snapshot_path.empty()) {
        g_saver_snapshot_path =
            FileSystemUtils::ResolveLocalStateRootDirectory() / L"state" / L"power_saver_state.toml";
    }

    while (g_custom_saver_applied.load(std::memory_order_relaxed) !=
           g_custom_saver_desired.load(std::memory_order_acquire)) {
        const bool want_enable = g_custom_saver_desired.load(std::memory_order_acquire);

        if (want_enable) {
            PowerSaverSnapshotData snap{};

            // 1. Capture baseline Power Mode (Actual Overlay preferred, Classic Scheme fallback)
            const auto& overlay_api = GetOverlayPowerApi();
            GUID actual_overlay{};
            if (overlay_api.get_actual != nullptr &&
                overlay_api.set_active != nullptr &&
                overlay_api.get_actual(&actual_overlay) == ERROR_SUCCESS) {
                snap.power_mode_kind = "overlay";
                snap.power_mode_guid = FormatGuidAscii(actual_overlay);
            } else {
                GUID* active_scheme = nullptr;
                if (::PowerGetActiveScheme(nullptr, &active_scheme) == ERROR_SUCCESS &&
                    active_scheme != nullptr) {
                    snap.power_mode_kind = "scheme";
                    snap.power_mode_guid = FormatGuidAscii(*active_scheme);
                    ::LocalFree(active_scheme);
                }
            }

            // 2. Capture high-refresh (>62Hz) or DRR displays that can lock cleanly to 60Hz
            struct PendingDisplayLock {
                std::wstring device_name;
                DEVMODEW target_dm{};
                bool has_target_dm = false;
                bool disable_drr = false;
            };
            std::vector<PendingDisplayLock> pending_locks;

            for (DWORD idx = 0; idx < 32; ++idx) {
                DISPLAY_DEVICEW dd{};
                dd.cb = sizeof(dd);
                if (!::EnumDisplayDevicesW(nullptr, idx, &dd, 0)) {
                    break;
                }
                if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0 ||
                    (dd.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0) {
                    continue;
                }

                DEVMODEW cur_dm{};
                cur_dm.dmSize = sizeof(cur_dm);
                if (!::EnumDisplaySettingsExW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur_dm, 0)) {
                    continue;
                }

                const DisplayAdvancedInfo adv_info = QueryDisplayAdvancedInfo(dd.DeviceName);
                // Only lock built-in panels (eDP/LVDS/Internal) to 60Hz during power saver.
                // External monitors are AC-powered and switching refresh rate forces a 1-3s
                // Link Training blackout and DDC/CI dropout without meaningful battery savings.
                if (!adv_info.is_internal) {
                    continue;
                }
                const bool is_drr = adv_info.drr_enabled;
                if (!is_drr && cur_dm.dmDisplayFrequency <= 62u) {
                    continue;
                }

                DEVMODEW target_60_dm{};
                const bool has_60_dm = FindTestableRefreshMode(dd.DeviceName, cur_dm, 60u, target_60_dm);
                if (has_60_dm || is_drr) {
                    SavedDisplayRefreshEntry saved_entry{};
                    saved_entry.device_name = dd.DeviceName;
                    saved_entry.monitor_id = QueryPrimaryMonitorHardwareId(dd.DeviceName);
                    saved_entry.refresh_hz =
                        (is_drr && adv_info.drr_physical_hz > 62u)
                            ? adv_info.drr_physical_hz
                            : cur_dm.dmDisplayFrequency;
                    saved_entry.was_drr = is_drr;
                    snap.displays.push_back(std::move(saved_entry));
                    pending_locks.push_back(
                        PendingDisplayLock{dd.DeviceName, target_60_dm, has_60_dm, is_drr});
                }
            }

            // 3. Capture Brightness (skip extra dimming if OS low-battery saver is already active)
            SYSTEM_POWER_STATUS sps{};
            const bool os_low_battery_saver =
                (::GetSystemPowerStatus(&sps) != FALSE &&
                 sps.ACLineStatus == 0u &&
                 sps.SystemStatusFlag == 1u);
            if (!os_low_battery_saver && query_brightness && apply_brightness) {
                if (const auto cur_b = query_brightness();
                    cur_b.has_value() && *cur_b > 25) {
                    snap.original_brightness = *cur_b;
                    snap.applied_brightness = (std::max)(20, *cur_b - 20);
                }
            }

            // 4. Persist snapshot atomically BEFORE mutating hardware/OS states
            snap.auto_enabled = g_custom_saver_auto_enabled.load(std::memory_order_acquire);
            (void)FileSystemUtils::EnsureDirectoryExists(g_saver_snapshot_path.parent_path());
            (void)FileSystemUtils::WriteTextFileAtomic(
                g_saver_snapshot_path, SerializePowerSaverSnapshot(snap));
            g_cached_saver_snapshot = snap;
            g_has_cached_saver_snapshot = true;

            // 5. Apply Power Mode, 60Hz Display Lock & Brightness Reduction
            ApplyPowerSaverModeFromKind(snap.power_mode_kind);

            for (const auto& lock_item : pending_locks) {
                if (lock_item.disable_drr) {
                    (void)SetDisplayDrrEnabled(lock_item.device_name, false);
                }
                if (lock_item.has_target_dm) {
                    DEVMODEW dm_copy = lock_item.target_dm;
                    (void)::ChangeDisplaySettingsExW(
                        lock_item.device_name.c_str(), &dm_copy, nullptr, 0, nullptr);
                } else if (lock_item.disable_drr) {
                    DEVMODEW after_dm{};
                    after_dm.dmSize = sizeof(after_dm);
                    if (::EnumDisplaySettingsExW(
                            lock_item.device_name.c_str(), ENUM_CURRENT_SETTINGS, &after_dm, 0) &&
                        after_dm.dmDisplayFrequency > 62u) {
                        DEVMODEW target_60_dm{};
                        if (FindTestableRefreshMode(
                                lock_item.device_name.c_str(), after_dm, 60u, target_60_dm)) {
                            (void)::ChangeDisplaySettingsExW(
                                lock_item.device_name.c_str(), &target_60_dm, nullptr, 0, nullptr);
                        }
                    }
                }
            }

            if (snap.applied_brightness >= 0 && apply_brightness) {
                apply_brightness(snap.applied_brightness);
            }

            g_custom_saver_applied.store(true, std::memory_order_release);
        } else {
            PowerSaverSnapshotData snap{};
            std::string raw_utf8;
            if (FileSystemUtils::ReadTextFileUtf8(g_saver_snapshot_path, raw_utf8) &&
                ParsePowerSaverSnapshot(raw_utf8, snap)) {
                // Loaded from disk
            } else if (g_has_cached_saver_snapshot) {
                snap = g_cached_saver_snapshot;
            }

            // 1. Restore Power Mode
            RestorePowerModeFromSnapshot(snap);

            // 2. Restore Display Refresh Rates & DRR only if still at the 60Hz non-DRR state
            //    injected by Power Saver (respecting any manual refresh/DRR change by the user).
            for (const auto& entry : snap.displays) {
                if (entry.refresh_hz == 0 && !entry.was_drr) {
                    continue;
                }
                const std::wstring live_dev = ResolveLiveGdiDeviceName(entry);
                if (live_dev.empty()) {
                    continue;
                }
                DEVMODEW cur_dm{};
                cur_dm.dmSize = sizeof(cur_dm);
                if (!::EnumDisplaySettingsExW(live_dev.c_str(), ENUM_CURRENT_SETTINGS, &cur_dm, 0)) {
                    continue;
                }
                const DisplayAdvancedInfo live_adv = QueryDisplayAdvancedInfo(live_dev);
                const bool still_at_saver_lock =
                    !live_adv.drr_enabled &&
                    cur_dm.dmDisplayFrequency >= 58u &&
                    cur_dm.dmDisplayFrequency <= 62u;
                if (!still_at_saver_lock) {
                    continue;
                }
                if (entry.refresh_hz > 0 && cur_dm.dmDisplayFrequency != entry.refresh_hz) {
                    DEVMODEW restore_dm{};
                    if (FindTestableRefreshMode(live_dev.c_str(), cur_dm, entry.refresh_hz, restore_dm)) {
                        (void)::ChangeDisplaySettingsExW(
                            live_dev.c_str(), &restore_dm, nullptr, 0, nullptr);
                    }
                }
                if (entry.was_drr) {
                    (void)SetDisplayDrrEnabled(live_dev, true);
                }
            }

            // 3. Restore Brightness only if user did not manually adjust it in the meantime
            if (snap.original_brightness >= 0 &&
                snap.applied_brightness >= 0 &&
                query_brightness &&
                apply_brightness) {
                if (const auto now_b = query_brightness();
                    now_b.has_value() && std::abs(*now_b - snap.applied_brightness) <= 2) {
                    apply_brightness(snap.original_brightness);
                }
            }

            // 4. Destroy snapshot file on disable
            DeleteSnapshotFileSafe(g_saver_snapshot_path);
            g_cached_saver_snapshot = {};
            g_has_cached_saver_snapshot = false;
            g_custom_saver_applied.store(false, std::memory_order_release);
        }
    }
}

std::wstring PowerAndSession::GetCurrentUserDisplayName() {
    // 1. Try NameDisplay (full display name, e.g. Microsoft Account or Domain display name)
    ULONG size = 0;
    ::GetUserNameExW(NameDisplay, nullptr, &size);
    if (size > 1) {
        std::wstring buf(static_cast<size_t>(size), L'\0');
        if (::GetUserNameExW(NameDisplay, buf.data(), &size) && buf[0] != L'\0') {
            buf.resize(std::wcslen(buf.c_str()));
            return buf;
        }
    }

    // 2. Fallback to standard local account username
    wchar_t username[256]{};
    DWORD uname_len = static_cast<DWORD>(std::size(username));
    if (::GetUserNameW(username, &uname_len) && username[0] != L'\0') {
        return std::wstring(username);
    }

    return L"User";
}

std::wstring PowerAndSession::GetCurrentUserSidString() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return {};
    }

    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return {};
    }

    std::vector<uint8_t> buffer(needed);
    std::wstring sid_str;
    if (::GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed)) {
        const auto* token_user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
        LPWSTR raw_sid = nullptr;
        if (token_user->User.Sid != nullptr &&
            ::ConvertSidToStringSidW(token_user->User.Sid, &raw_sid) &&
            raw_sid != nullptr) {
            sid_str = raw_sid;
            ::LocalFree(raw_sid);
        }
    }

    ::CloseHandle(token);
    return sid_str;
}

std::filesystem::path PowerAndSession::GetCurrentUserAvatarPath(
    std::wstring_view user_sid) {
    const std::wstring sid =
        user_sid.empty() ? GetCurrentUserSidString() : std::wstring(user_sid);

    // 1. Query HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\AccountPicture\Users\{User-SID}
    if (!sid.empty()) {
        const std::wstring subkey =
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users\\" + sid;

        HKEY hkey = nullptr;
        if (::RegOpenKeyExW(
                HKEY_LOCAL_MACHINE,
                subkey.c_str(),
                0,
                KEY_READ | KEY_WOW64_64KEY,
                &hkey) == ERROR_SUCCESS) {
            static constexpr const wchar_t* kImageValueNames[] = {
                L"Image1080",
                L"Image448",
                L"Image240",
                L"Image192",
                L"Image96",
                L"Image48",
            };

            for (const wchar_t* val_name : kImageValueNames) {
                wchar_t path_buf[MAX_PATH * 2]{};
                DWORD cb_data = sizeof(path_buf);
                DWORD value_type = 0;
                if (::RegQueryValueExW(
                        hkey,
                        val_name,
                        nullptr,
                        &value_type,
                        reinterpret_cast<LPBYTE>(path_buf),
                        &cb_data) == ERROR_SUCCESS &&
                    (value_type == REG_SZ || value_type == REG_EXPAND_SZ)) {
                    path_buf[std::size(path_buf) - 1] = L'\0';
                    if (path_buf[0] != L'\0') {
                        std::wstring resolved_path =
                            (value_type == REG_EXPAND_SZ)
                                ? ProcessLauncher::ExpandEnvStrings(path_buf)
                                : std::wstring(path_buf);
                        std::filesystem::path candidate(resolved_path);
                        if (FileExistsNonEmpty(candidate)) {
                            ::RegCloseKey(hkey);
                            return candidate;
                        }
                    }
                }
            }
            ::RegCloseKey(hkey);
        }
    }

    // 2. Fallback to shell32!SHGetUserPicturePathEx (#261)
    if (auto get_pic_fn = GetSHGetUserPicturePathExFn()) {
        wchar_t pic_path[MAX_PATH * 2]{};
        wchar_t src_path[MAX_PATH * 2]{};
        if (SUCCEEDED(get_pic_fn(
                nullptr,
                0,
                nullptr,
                pic_path,
                static_cast<UINT>(std::size(pic_path)),
                src_path,
                static_cast<UINT>(std::size(src_path))))) {
            std::filesystem::path candidate(pic_path);
            if (FileExistsNonEmpty(candidate)) {
                return candidate;
            }
        }
    }

    return {};
}

UserProfileInfo PowerAndSession::QueryCurrentUserProfile() {
    UserProfileInfo info{};
    info.display_name = GetCurrentUserDisplayName();
    info.sid_string = GetCurrentUserSidString();
    info.avatar_image_path = GetCurrentUserAvatarPath(info.sid_string);
    info.is_remote_session = IsRemoteDesktopSession();
    info.is_hibernate_supported = IsHibernateSupported();
    return info;
}

bool PowerAndSession::IsRemoteDesktopSession() noexcept {
    return ::GetSystemMetrics(SM_REMOTESESSION) != 0;
}

bool PowerAndSession::IsHibernateSupported() noexcept {
    SYSTEM_POWER_CAPABILITIES spc{};
    if (!::GetPwrCapabilities(&spc)) {
        return false;
    }
    return (spc.HiberFilePresent != FALSE) && (spc.SystemS4 != FALSE);
}

Status PowerAndSession::LockScreen() noexcept {
    if (!::LockWorkStation()) {
        return Status::Err(
            ErrorCode::Win32Error,
            L"LockWorkStation failed",
            static_cast<int32_t>(::GetLastError()));
    }
    return Status::Ok();
}

Status PowerAndSession::SignOutSession() noexcept {
    // Never attach EWX_FORCE so unsaved-document block UI works natively
    if (!::ExitWindowsEx(
            EWX_LOGOFF, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER)) {
        return Status::Err(
            ErrorCode::Win32Error,
            L"ExitWindowsEx(EWX_LOGOFF) failed",
            static_cast<int32_t>(::GetLastError()));
    }
    return Status::Ok();
}

Status PowerAndSession::DisconnectRemoteSession() noexcept {
    if (!IsRemoteDesktopSession()) {
        return Status::Err(
            ErrorCode::NotSupported, L"Current session is not a Remote Desktop session");
    }
    if (!::WTSDisconnectSession(
            WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, FALSE)) {
        return Status::Err(
            ErrorCode::Win32Error,
            L"WTSDisconnectSession failed",
            static_cast<int32_t>(::GetLastError()));
    }
    return Status::Ok();
}

void PowerAndSession::OpenAccountSettingsAsync() {
    ProcessLauncher::OpenUriAsync(L"ms-settings:accounts");
}

void PowerAndSession::OpenSystemSettingsAsync() {
    ProcessLauncher::OpenUriAsync(L"ms-settings:");
}

bool PowerAndSession::EnableShutdownPrivilege() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(
            ::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return false;
    }

    TOKEN_PRIVILEGES tp{};
    if (!::LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) {
        ::CloseHandle(token);
        return false;
    }

    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    const BOOL adjusted = ::AdjustTokenPrivileges(
        token, FALSE, &tp, sizeof(TOKEN_PRIVILEGES), nullptr, nullptr);
    const DWORD last_err = ::GetLastError();
    ::CloseHandle(token);

    return (adjusted != FALSE) && (last_err == ERROR_SUCCESS);
}

Status PowerAndSession::EnterSleep() noexcept {
    if (!::SetSuspendState(FALSE, FALSE, FALSE)) {
        return Status::Err(
            ErrorCode::Win32Error,
            L"SetSuspendState(Sleep) failed",
            static_cast<int32_t>(::GetLastError()));
    }
    return Status::Ok();
}

Status PowerAndSession::EnterHibernate() noexcept {
    if (!IsHibernateSupported()) {
        return Status::Err(
            ErrorCode::NotSupported, L"Hibernate is not enabled on this system");
    }
    if (!::SetSuspendState(TRUE, FALSE, FALSE)) {
        return Status::Err(
            ErrorCode::Win32Error,
            L"SetSuspendState(Hibernate) failed",
            static_cast<int32_t>(::GetLastError()));
    }
    return Status::Ok();
}

Status PowerAndSession::ShutdownSystem(bool full_cold_shutdown) noexcept {
    if (!EnableShutdownPrivilege()) {
        return Status::Err(
            ErrorCode::AccessDenied,
            L"Failed to enable SE_SHUTDOWN_NAME privilege",
            static_cast<int32_t>(::GetLastError()));
    }

    // - Normal click: EWX_SHUTDOWN | EWX_HYBRID_SHUTDOWN | EWX_POWEROFF (100% Fast Startup compatible)
    // - Shift + click: Strip EWX_HYBRID_SHUTDOWN for a full cold shutdown
    // - Never attach EWX_FORCE
    UINT flags = EWX_SHUTDOWN | EWX_POWEROFF;
    if (!full_cold_shutdown) {
        flags |= EWX_HYBRID_SHUTDOWN;
    }

    const DWORD reason =
        SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;

    if (!::ExitWindowsEx(flags, reason)) {
        return Status::Err(
            ErrorCode::Win32Error,
            L"ExitWindowsEx(Shutdown) failed",
            static_cast<int32_t>(::GetLastError()));
    }
    return Status::Ok();
}

Status PowerAndSession::RestartSystem(bool boot_to_winre) noexcept {
    if (!EnableShutdownPrivilege()) {
        return Status::Err(
            ErrorCode::AccessDenied,
            L"Failed to enable SE_SHUTDOWN_NAME privilege",
            static_cast<int32_t>(::GetLastError()));
    }

    const DWORD reason =
        SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;

    if (boot_to_winre) {
        // Shift + Restart boots into WinRE Advanced Startup Options (EWX_BOOTOPTIONS)
        if (::ExitWindowsEx(EWX_REBOOT | EWX_BOOTOPTIONS, reason)) {
            return Status::Ok();
        }
    }

    if (!::ExitWindowsEx(EWX_REBOOT, reason)) {
        return Status::Err(
            ErrorCode::Win32Error,
            L"ExitWindowsEx(EWX_REBOOT) failed",
            static_cast<int32_t>(::GetLastError()));
    }
    return Status::Ok();
}

Status PowerAndSession::ShutdownAndInstallUpdates() noexcept {
    if (!EnableShutdownPrivilege()) {
        return Status::Err(
            ErrorCode::AccessDenied,
            L"Failed to enable SE_SHUTDOWN_NAME privilege",
            static_cast<int32_t>(::GetLastError()));
    }

    // Omit SHUTDOWN_HYBRID and SHUTDOWN_FORCE_* so Windows cleanly prompts on unsaved work
    // and commits pending updates before powering off.
    const DWORD reason =
        SHTDN_REASON_MAJOR_OPERATINGSYSTEM | SHTDN_REASON_MINOR_UPGRADE | SHTDN_REASON_FLAG_PLANNED;
    const DWORD rc = ::InitiateShutdownW(
        nullptr,
        nullptr,
        0,
        SHUTDOWN_POWEROFF | SHUTDOWN_INSTALL_UPDATES,
        reason);
    if (rc == ERROR_SUCCESS) {
        return Status::Ok();
    }

    // Fallback to non-hybrid cold shutdown so pending CBS operations still commit.
    return ShutdownSystem(true);
}

Status PowerAndSession::RestartAndInstallUpdates(bool boot_to_winre) noexcept {
    if (boot_to_winre) {
        return RestartSystem(true);
    }
    if (!EnableShutdownPrivilege()) {
        return Status::Err(
            ErrorCode::AccessDenied,
            L"Failed to enable SE_SHUTDOWN_NAME privilege",
            static_cast<int32_t>(::GetLastError()));
    }

    const DWORD reason =
        SHTDN_REASON_MAJOR_OPERATINGSYSTEM | SHTDN_REASON_MINOR_UPGRADE | SHTDN_REASON_FLAG_PLANNED;
    const DWORD rc = ::InitiateShutdownW(
        nullptr,
        nullptr,
        0,
        SHUTDOWN_RESTART | SHUTDOWN_INSTALL_UPDATES,
        reason);
    if (rc == ERROR_SUCCESS) {
        return Status::Ok();
    }

    return RestartSystem(false);
}

} // namespace liteshell::os
