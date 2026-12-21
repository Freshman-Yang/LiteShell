#include "os/pch.h"
#include "os/services/SystemSettingsService.h"
#include "os/system/ProcessLauncher.h"
#include <cwctype>
#include <numeric>
#include <winsvc.h>
#include <winspool.h>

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
constexpr UINT32 kDisplayConfigDeviceInfoSetWcgState = 17u;

constexpr UINT32 kAdvancedColorModeWcg = 1u;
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

struct DisplayConfigSetWcgStateLocal {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
};

static_assert(sizeof(DisplayConfigGetAdvancedColorInfoLocal) == sizeof(DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO));
static_assert(sizeof(DisplayConfigSetAdvancedColorStateLocal) == sizeof(DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE));
static_assert(sizeof(DisplayConfigGetAdvancedColorInfo2Local) == 36u);
static_assert(sizeof(DisplayConfigSetHdrStateLocal) == 24u);
static_assert(sizeof(DisplayConfigSetWcgStateLocal) == 24u);

// Minimal SDK-independent WCS / ICM ABI definitions (mscms.dll)
constexpr DWORD kWcsScopeSystemWide = 0u;
constexpr DWORD kWcsScopeCurrentUser = 1u;
constexpr DWORD kColorProfileTypeIcc = 0u;
constexpr DWORD kColorProfileSubTypeStandardDisplay = 7u;  // CPST_STANDARD_DISPLAY_COLOR_MODE
constexpr DWORD kColorProfileSubTypeExtendedDisplay = 8u;  // CPST_EXTENDED_DISPLAY_COLOR_MODE
constexpr DWORD kIcmClassMonitor = 0x6D6E7472u;            // 'mntr'
constexpr DWORD kIcmTagDesc = 0x64657363u;                 // 'desc'
constexpr DWORD kIcmProfileFilename = 1u;
constexpr DWORD kIcmProfileRead = 1u;
constexpr DWORD kIcmEnumTypeVersion = 0x0300u;
constexpr DWORD kIcmEtDeviceName = 0x00000001u;
constexpr DWORD kIcmEtStandardDisplayColor = 0x00020000u;
constexpr DWORD kIcmEtExtendedDisplayColor = 0x00040000u;

struct IcmProfileLocal {
    DWORD dwType;
    PVOID pProfileData;
    DWORD cbDataSize;
};

struct IcmEnumTypeWLocal {
    DWORD dwSize;
    DWORD dwVersion;
    DWORD dwFields;
    PCWSTR pDeviceName;
    DWORD dwMediaType;
    DWORD dwDitheringMode;
    DWORD dwResolution[2];
    DWORD dwCMMType;
    DWORD dwClass;
    DWORD dwDataColorSpace;
    DWORD dwConnectionSpace;
    DWORD dwSignature;
    DWORD dwPlatform;
    DWORD dwProfileFlags;
    DWORD dwManufacturer;
    DWORD dwModel;
    DWORD dwAttributes[2];
    DWORD dwRenderingIntent;
    DWORD dwCreator;
    DWORD dwDeviceClass;
};

struct MscmsApi {
    using FnGetDisplayUserScope = HRESULT(WINAPI*)(LUID, UINT32, DWORD*);
    using FnGetDisplayList = HRESULT(WINAPI*)(DWORD, LUID, UINT32, LPWSTR**, PDWORD);
    using FnGetDisplayDefault = HRESULT(WINAPI*)(DWORD, LUID, UINT32, DWORD, DWORD, LPWSTR*);
    using FnAddDisplayAssociation = HRESULT(WINAPI*)(DWORD, PCWSTR, LUID, UINT32, BOOL, BOOL);
    using FnRemoveDisplayAssociation = HRESULT(WINAPI*)(DWORD, PCWSTR, LUID, UINT32, BOOL);
    using FnSetDisplayDefaultAssociation = HRESULT(WINAPI*)(DWORD, PCWSTR, DWORD, DWORD, LUID, UINT32);
    using FnWcsSetUsePerUserProfiles = BOOL(WINAPI*)(PCWSTR, DWORD, BOOL);
    using FnWcsEnumColorProfilesSize = BOOL(WINAPI*)(DWORD, IcmEnumTypeWLocal*, PDWORD);
    using FnWcsEnumColorProfiles = BOOL(WINAPI*)(DWORD, IcmEnumTypeWLocal*, PBYTE, DWORD, PDWORD);
    using FnInstallColorProfileW = BOOL(WINAPI*)(PCWSTR, PCWSTR);
    using FnOpenColorProfileW = HANDLE(WINAPI*)(IcmProfileLocal*, DWORD, DWORD, DWORD);
    using FnCloseColorProfile = BOOL(WINAPI*)(HANDLE);
    using FnGetColorProfileElement = BOOL(WINAPI*)(HANDLE, DWORD, DWORD, PDWORD, PVOID, PBOOL);
    using FnInternalRefreshCalibration = BOOL(WINAPI*)(PCWSTR, DWORD);

    HMODULE module{nullptr};
    FnGetDisplayUserScope get_display_user_scope{nullptr};
    FnGetDisplayList get_display_list{nullptr};
    FnGetDisplayDefault get_display_default{nullptr};
    FnAddDisplayAssociation add_display_association{nullptr};
    FnRemoveDisplayAssociation remove_display_association{nullptr};
    FnSetDisplayDefaultAssociation set_display_default_association{nullptr};
    FnWcsSetUsePerUserProfiles wcs_set_use_per_user_profiles{nullptr};
    FnWcsEnumColorProfilesSize wcs_enum_color_profiles_size{nullptr};
    FnWcsEnumColorProfiles wcs_enum_color_profiles{nullptr};
    FnInstallColorProfileW install_color_profile{nullptr};
    FnOpenColorProfileW open_color_profile{nullptr};
    FnCloseColorProfile close_color_profile{nullptr};
    FnGetColorProfileElement get_color_profile_element{nullptr};
    FnInternalRefreshCalibration internal_refresh_calibration{nullptr};

    MscmsApi() noexcept {
        module = ::LoadLibraryExW(L"mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module == nullptr) {
            return;
        }
        get_display_user_scope = reinterpret_cast<FnGetDisplayUserScope>(
            ::GetProcAddress(module, "ColorProfileGetDisplayUserScope"));
        get_display_list = reinterpret_cast<FnGetDisplayList>(
            ::GetProcAddress(module, "ColorProfileGetDisplayList"));
        get_display_default = reinterpret_cast<FnGetDisplayDefault>(
            ::GetProcAddress(module, "ColorProfileGetDisplayDefault"));
        add_display_association = reinterpret_cast<FnAddDisplayAssociation>(
            ::GetProcAddress(module, "ColorProfileAddDisplayAssociation"));
        remove_display_association = reinterpret_cast<FnRemoveDisplayAssociation>(
            ::GetProcAddress(module, "ColorProfileRemoveDisplayAssociation"));
        set_display_default_association = reinterpret_cast<FnSetDisplayDefaultAssociation>(
            ::GetProcAddress(module, "ColorProfileSetDisplayDefaultAssociation"));
        wcs_set_use_per_user_profiles = reinterpret_cast<FnWcsSetUsePerUserProfiles>(
            ::GetProcAddress(module, "WcsSetUsePerUserProfiles"));
        wcs_enum_color_profiles_size = reinterpret_cast<FnWcsEnumColorProfilesSize>(
            ::GetProcAddress(module, "WcsEnumColorProfilesSize"));
        wcs_enum_color_profiles = reinterpret_cast<FnWcsEnumColorProfiles>(
            ::GetProcAddress(module, "WcsEnumColorProfiles"));
        install_color_profile = reinterpret_cast<FnInstallColorProfileW>(
            ::GetProcAddress(module, "InstallColorProfileW"));
        open_color_profile = reinterpret_cast<FnOpenColorProfileW>(
            ::GetProcAddress(module, "OpenColorProfileW"));
        close_color_profile = reinterpret_cast<FnCloseColorProfile>(
            ::GetProcAddress(module, "CloseColorProfile"));
        get_color_profile_element = reinterpret_cast<FnGetColorProfileElement>(
            ::GetProcAddress(module, "GetColorProfileElement"));
        internal_refresh_calibration = reinterpret_cast<FnInternalRefreshCalibration>(
            ::GetProcAddress(module, "InternalRefreshCalibration"));
    }

    [[nodiscard]] bool CanQueryDisplayProfiles() const noexcept {
        return get_display_user_scope != nullptr &&
               get_display_list != nullptr &&
               get_display_default != nullptr;
    }

    [[nodiscard]] bool CanModifyDisplayProfiles() const noexcept {
        return get_display_user_scope != nullptr &&
               add_display_association != nullptr &&
               remove_display_association != nullptr &&
               set_display_default_association != nullptr &&
               wcs_set_use_per_user_profiles != nullptr;
    }
};

[[nodiscard]] const MscmsApi& GetMscmsApi() noexcept {
    static const MscmsApi api{};
    return api;
}

[[nodiscard]] bool IsSupportedIccExtension(std::wstring_view file_name) noexcept {
    const size_t dot = file_name.rfind(L'.');
    if (dot == std::wstring_view::npos) {
        return false;
    }
    const std::wstring_view ext = file_name.substr(dot);
    return (ext.size() == 4u) &&
           ((::_wcsnicmp(ext.data(), L".icc", 4u) == 0) ||
            (::_wcsnicmp(ext.data(), L".icm", 4u) == 0));
}

[[nodiscard]] std::wstring TrimWString(std::wstring_view sv) {
    size_t start = 0u;
    while (start < sv.size() && (sv[start] == L'\0' || std::iswspace(sv[start]) != 0)) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && (sv[end - 1u] == L'\0' || std::iswspace(sv[end - 1u]) != 0)) {
        --end;
    }
    return std::wstring(sv.substr(start, end - start));
}

[[nodiscard]] std::wstring FallbackProfileLabelFromFileName(std::wstring_view file_name) {
    const size_t slash = file_name.find_last_of(L"\\/");
    const std::wstring_view leaf =
        (slash == std::wstring_view::npos) ? file_name : file_name.substr(slash + 1u);
    const size_t dot = leaf.rfind(L'.');
    if (dot != std::wstring_view::npos && dot > 0u) {
        return std::wstring(leaf.substr(0u, dot));
    }
    return std::wstring(leaf);
}

[[nodiscard]] uint32_t ReadBe32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

[[nodiscard]] uint16_t ReadBe16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8u) | static_cast<uint16_t>(p[1]));
}

[[nodiscard]] std::wstring ReadIccProfileDisplayName(const MscmsApi& api, std::wstring_view file_name) {
    std::wstring fallback = FallbackProfileLabelFromFileName(file_name);
    if (file_name.empty() ||
        api.open_color_profile == nullptr ||
        api.close_color_profile == nullptr ||
        api.get_color_profile_element == nullptr) {
        return fallback;
    }

    std::wstring mutable_name(file_name);
    IcmProfileLocal prof{};
    prof.dwType = kIcmProfileFilename;
    prof.pProfileData = mutable_name.data();
    prof.cbDataSize = static_cast<DWORD>((mutable_name.size() + 1u) * sizeof(wchar_t));
    HANDLE h_prof = api.open_color_profile(&prof, kIcmProfileRead, FILE_SHARE_READ, OPEN_EXISTING);
    if (h_prof == nullptr) {
        return fallback;
    }

    std::wstring parsed;
    DWORD elem_size = 0u;
    BOOL is_ref = FALSE;
    (void)api.get_color_profile_element(h_prof, kIcmTagDesc, 0u, &elem_size, nullptr, &is_ref);
    if (elem_size >= 16u && elem_size <= 65536u) {
        std::vector<uint8_t> buf(elem_size);
        if (api.get_color_profile_element(
                h_prof, kIcmTagDesc, 0u, &elem_size, buf.data(), &is_ref) != FALSE &&
            elem_size >= 16u) {
            if (buf[0] == 'd' && buf[1] == 'e' && buf[2] == 's' && buf[3] == 'c') {
                const uint32_t ascii_len = ReadBe32(buf.data() + 8u);
                if (ascii_len > 0u && ascii_len <= elem_size - 12u) {
                    size_t valid_len = ascii_len;
                    while (valid_len > 0u && buf[12u + valid_len - 1u] == 0u) {
                        --valid_len;
                    }
                    if (valid_len > 0u) {
                        const int wlen = ::MultiByteToWideChar(
                            CP_ACP,
                            0,
                            reinterpret_cast<const char*>(buf.data() + 12u),
                            static_cast<int>(valid_len),
                            nullptr,
                            0);
                        if (wlen > 0) {
                            std::wstring tmp(static_cast<size_t>(wlen), L'\0');
                            (void)::MultiByteToWideChar(
                                CP_ACP,
                                0,
                                reinterpret_cast<const char*>(buf.data() + 12u),
                                static_cast<int>(valid_len),
                                tmp.data(),
                                wlen);
                            parsed = TrimWString(tmp);
                        }
                    }
                }
            } else if (buf[0] == 'm' && buf[1] == 'l' && buf[2] == 'u' && buf[3] == 'c') {
                const uint32_t rec_count = ReadBe32(buf.data() + 8u);
                const uint32_t rec_size = ReadBe32(buf.data() + 12u);
                if (rec_count > 0u && rec_size >= 12u && rec_count <= 256u) {
                    const LANGID ui_lang = ::GetUserDefaultUILanguage();
                    const bool prefer_zh = (PRIMARYLANGID(ui_lang) == LANG_CHINESE);
                    int best_score = -1;
                    std::wstring best_str;
                    for (uint32_t i = 0u; i < rec_count; ++i) {
                        const size_t rec_off = 16u + static_cast<size_t>(i) * rec_size;
                        if (rec_off + 12u > elem_size) {
                            break;
                        }
                        const uint16_t lang_code = ReadBe16(buf.data() + rec_off);
                        const uint32_t str_bytes = ReadBe32(buf.data() + rec_off + 4u);
                        const uint32_t str_off = ReadBe32(buf.data() + rec_off + 8u);
                        if (str_bytes < 2u || (str_bytes & 1u) != 0u ||
                            str_off > elem_size || str_bytes > elem_size - str_off) {
                            continue;
                        }
                        const size_t wchar_cnt = str_bytes / 2u;
                        std::wstring cand;
                        cand.reserve(wchar_cnt);
                        for (size_t c = 0u; c < wchar_cnt; ++c) {
                            const wchar_t ch =
                                static_cast<wchar_t>(ReadBe16(buf.data() + str_off + c * 2u));
                            if (ch != L'\0') {
                                cand.push_back(ch);
                            }
                        }
                        cand = TrimWString(cand);
                        if (cand.empty()) {
                            continue;
                        }
                        int score = 1;
                        if (prefer_zh && lang_code == 0x7A68u /* 'zh' */) {
                            score = 3;
                        } else if (lang_code == 0x656Eu /* 'en' */) {
                            score = 2;
                        }
                        if (score > best_score) {
                            best_score = score;
                            best_str = std::move(cand);
                        }
                    }
                    parsed = std::move(best_str);
                }
            }
        }
    }

    (void)api.close_color_profile(h_prof);
    return parsed.empty() ? fallback : parsed;
}

[[nodiscard]] std::wstring ResolveMonitorWcsDeviceId(std::wstring_view gdi_device_name) {
    if (gdi_device_name.empty()) {
        return {};
    }
    const std::wstring gdi_str(gdi_device_name);
    DISPLAY_DEVICEW mon{};
    mon.cb = sizeof(mon);
    for (DWORD idx = 0u; ::EnumDisplayDevicesW(gdi_str.c_str(), idx, &mon, 0u) != FALSE; ++idx) {
        if ((mon.StateFlags & DISPLAY_DEVICE_ACTIVE) != 0u && mon.DeviceID[0] != L'\0') {
            return std::wstring(mon.DeviceID);
        }
    }
    mon = {};
    mon.cb = sizeof(mon);
    if (::EnumDisplayDevicesW(gdi_str.c_str(), 0u, &mon, 0u) != FALSE && mon.DeviceID[0] != L'\0') {
        return std::wstring(mon.DeviceID);
    }
    return {};
}

[[nodiscard]] bool EnsureDisplayPerUserColorScope(
    const MscmsApi& api,
    std::wstring_view gdi_device_name,
    LUID target_adapter_id,
    UINT32 source_id) {
    if (!api.CanModifyDisplayProfiles()) {
        return false;
    }
    DWORD scope = kWcsScopeSystemWide;
    if (SUCCEEDED(api.get_display_user_scope(target_adapter_id, source_id, &scope)) &&
        scope == kWcsScopeCurrentUser) {
        return true;
    }

    const std::wstring mon_dev_id = ResolveMonitorWcsDeviceId(gdi_device_name);
    if (mon_dev_id.empty()) {
        return false;
    }
    if (api.wcs_set_use_per_user_profiles(mon_dev_id.c_str(), kIcmClassMonitor, TRUE) == FALSE) {
        return false;
    }
    scope = kWcsScopeSystemWide;
    return SUCCEEDED(api.get_display_user_scope(target_adapter_id, source_id, &scope)) &&
           scope == kWcsScopeCurrentUser;
}

void RefreshDisplayColorCalibration(const MscmsApi& api) noexcept {
    if (api.internal_refresh_calibration != nullptr) {
        (void)api.internal_refresh_calibration(nullptr, 0u);
    }
}

void AppendUniqueColorProfileEntry(
    const MscmsApi& api,
    std::vector<DisplayColorProfileEntry>& out_list,
    std::wstring_view file_name) {
    if (file_name.empty()) {
        return;
    }
    const std::wstring fname_str(file_name);
    for (const auto& existing : out_list) {
        if (::_wcsicmp(existing.file_name.c_str(), fname_str.c_str()) == 0) {
            return;
        }
    }
    DisplayColorProfileEntry entry{};
    entry.file_name = fname_str;
    entry.display_name = ReadIccProfileDisplayName(api, fname_str);
    out_list.push_back(std::move(entry));
}

void QueryDisplayColorProfileGroup(
    const MscmsApi& api,
    DWORD scope,
    const std::wstring& monitor_wcs_dev_id,
    LUID target_adapter_id,
    UINT32 source_id,
    bool is_hdr_group,
    bool matches_active_mode,
    std::vector<DisplayColorProfileEntry>& out_profiles,
    std::wstring& out_default_file,
    std::wstring& out_default_name) {
    out_profiles.clear();
    out_default_file.clear();
    out_default_name.clear();

    if (!monitor_wcs_dev_id.empty() &&
        api.wcs_enum_color_profiles_size != nullptr &&
        api.wcs_enum_color_profiles != nullptr) {
        IcmEnumTypeWLocal et{};
        et.dwSize = sizeof(et);
        et.dwVersion = kIcmEnumTypeVersion;
        et.dwFields = kIcmEtDeviceName |
                      (is_hdr_group ? kIcmEtExtendedDisplayColor : kIcmEtStandardDisplayColor);
        et.pDeviceName = monitor_wcs_dev_id.c_str();

        DWORD buf_bytes = 0u;
        if (api.wcs_enum_color_profiles_size(scope, &et, &buf_bytes) != FALSE &&
            buf_bytes > sizeof(wchar_t) && buf_bytes <= 4u * 1024u * 1024u) {
            std::vector<BYTE> raw_buf(buf_bytes);
            DWORD count = 0u;
            if (api.wcs_enum_color_profiles(scope, &et, raw_buf.data(), buf_bytes, &count) != FALSE) {
                const wchar_t* cur = reinterpret_cast<const wchar_t*>(raw_buf.data());
                const wchar_t* const end = cur + (buf_bytes / sizeof(wchar_t));
                while (cur < end && *cur != L'\0') {
                    const size_t max_len = static_cast<size_t>(end - cur);
                    const size_t len = ::wcsnlen(cur, max_len);
                    AppendUniqueColorProfileEntry(api, out_profiles, std::wstring_view(cur, len));
                    if (len >= max_len) {
                        break;
                    }
                    cur += len + 1u;
                }
            }
        }
    }

    // Fallback to ColorProfileGetDisplayList for the currently active mode if WcsEnum returned empty
    if (out_profiles.empty() && matches_active_mode && api.get_display_list != nullptr) {
        LPWSTR* raw_list = nullptr;
        DWORD raw_count = 0u;
        if (SUCCEEDED(api.get_display_list(
                scope, target_adapter_id, source_id, &raw_list, &raw_count)) &&
            raw_list != nullptr) {
            out_profiles.reserve(raw_count);
            for (DWORD i = 0u; i < raw_count; ++i) {
                if (raw_list[i] != nullptr && raw_list[i][0] != L'\0') {
                    AppendUniqueColorProfileEntry(api, out_profiles, raw_list[i]);
                }
            }
            ::LocalFree(raw_list);
        }
    }

    const DWORD sub_type = is_hdr_group
        ? kColorProfileSubTypeExtendedDisplay
        : kColorProfileSubTypeStandardDisplay;
    LPWSTR def_name = nullptr;
    if (SUCCEEDED(api.get_display_default(
            scope,
            target_adapter_id,
            source_id,
            kColorProfileTypeIcc,
            sub_type,
            &def_name)) &&
        def_name != nullptr && def_name[0] != L'\0') {
        out_default_file.assign(def_name);
        AppendUniqueColorProfileEntry(api, out_profiles, def_name);
        for (const auto& entry : out_profiles) {
            if (::_wcsicmp(entry.file_name.c_str(), def_name) == 0) {
                out_default_name = entry.display_name;
                break;
            }
        }
        if (out_default_name.empty()) {
            out_default_name = ReadIccProfileDisplayName(api, def_name);
        }
        ::LocalFree(def_name);
    } else if (def_name != nullptr) {
        ::LocalFree(def_name);
    }

    // Windows WCS stores the active default profile by moving it to the end of
    // the REG_MULTI_SZ association list (mscms!SetLastStringInMultiSz). Sort
    // deterministically so switching the default profile never shuffles UI order.
    std::sort(
        out_profiles.begin(),
        out_profiles.end(),
        [](const DisplayColorProfileEntry& a, const DisplayColorProfileEntry& b) {
            const int name_cmp = ::StrCmpLogicalW(a.display_name.c_str(), b.display_name.c_str());
            if (name_cmp != 0) {
                return name_cmp < 0;
            }
            const int file_ci_cmp = ::CompareStringOrdinal(
                a.file_name.c_str(), -1, b.file_name.c_str(), -1, TRUE);
            if (file_ci_cmp != CSTR_EQUAL) {
                return file_ci_cmp == CSTR_LESS_THAN;
            }
            return ::CompareStringOrdinal(
                a.file_name.c_str(), -1, b.file_name.c_str(), -1, FALSE) == CSTR_LESS_THAN;
        });
}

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
// Windows Energy Saver subgroup (SUB_ENERGYSAVER) & DC battery threshold (ESBATTTHRESHOLD)
constexpr GUID kGuidEnergySaverSubgroup = {
    0xDE830923u, 0xA562u, 0x41AFu, {0xA0u, 0x86u, 0xE3u, 0xA2u, 0xC6u, 0xBAu, 0xD2u, 0xDAu}
};
constexpr GUID kGuidEnergySaverBatteryThreshold = {
    0xE69653CAu, 0xCF7Fu, 0x4F05u, {0xAAu, 0x73u, 0xCBu, 0x83u, 0x3Fu, 0xA9u, 0x0Au, 0xD4u}
};
constexpr GUID kGuidSleepSubgroup = {
    0x238C9FA8u, 0x0AADu, 0x41EDu, {0x83u, 0xF4u, 0x97u, 0xBEu, 0x24u, 0x2Cu, 0x8Fu, 0x20u}
};
constexpr GUID kGuidStandbyTimeout = {
    0x29F6C1DBu, 0x86DAu, 0x48C5u, {0x9Fu, 0xDBu, 0xF2u, 0xB6u, 0x7Bu, 0x1Fu, 0x44u, 0xDAu}
};
constexpr GUID kGuidSystemButtonsSubgroup = {
    0x4F971E89u, 0xEEBDu, 0x4455u, {0xA8u, 0xDEu, 0x9Eu, 0x59u, 0x04u, 0x0Eu, 0x73u, 0x47u}
};
constexpr GUID kGuidPowerButtonAction = {
    0x7648EFA3u, 0xDD9Cu, 0x4E3Eu, {0xB5u, 0x66u, 0x50u, 0xF9u, 0x29u, 0x38u, 0x62u, 0x80u}
};
constexpr GUID kGuidNoSubgroup = {
    0xFEA3413Eu, 0x7E05u, 0x4911u, {0x9Au, 0x71u, 0x70u, 0x03u, 0x31u, 0xF1u, 0xC2u, 0x94u}
};
constexpr GUID kGuidConsoleLock = {
    0x0E796BDBu, 0x100Du, 0x47D6u, {0xA2u, 0xD5u, 0xF7u, 0xD2u, 0xDAu, 0xA5u, 0x1Fu, 0x51u}
};
constexpr GUID kGuidLidCloseAction = {
    0x5CA83367u, 0x6E45u, 0x459Fu, {0xA2u, 0x7Bu, 0x47u, 0x6Bu, 0x1Du, 0x01u, 0xC9u, 0x36u}
};

[[nodiscard]] PowerButtonAction PowerButtonActionFromIndex(DWORD idx) noexcept {
    switch (idx) {
        case 0:  return PowerButtonAction::DoNothing;
        case 1:  return PowerButtonAction::Sleep;
        case 2:  return PowerButtonAction::Hibernate;
        case 3:  return PowerButtonAction::ShutDown;
        default: return PowerButtonAction::Sleep;
    }
}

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

struct DisplayColorQueryState {
    bool hdr_supported{false};
    bool hdr_enabled{false};
    bool wcg_supported{false};
    bool wcg_enabled{false};
    bool used_v2{false};
};

[[nodiscard]] DisplayColorQueryState QueryPathColorState(
    const DISPLAYCONFIG_PATH_INFO& path) noexcept {
    DisplayColorQueryState state{};
    DisplayConfigGetAdvancedColorInfo2Local color2{};
    color2.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(
        kDisplayConfigDeviceInfoGetAdvancedColorInfo2);
    color2.header.size = sizeof(color2);
    color2.header.adapterId = path.targetInfo.adapterId;
    color2.header.id = path.targetInfo.id;
    if (::DisplayConfigGetDeviceInfo(&color2.header) == ERROR_SUCCESS) {
        // bit 3 = advancedColorLimitedByPolicy,
        // bit 4 = highDynamicRangeSupported, bit 5 = highDynamicRangeUserEnabled,
        // bit 6 = wideColorSupported (ACM), bit 7 = wideColorUserEnabled (ACM),
        // activeColorMode: 0=SDR, 1=WCG(ACM), 2=HDR
        state.used_v2 = true;
        const bool limited_by_policy = ((color2.value & 0x8u) != 0u);
        state.hdr_supported = !limited_by_policy && ((color2.value & 0x10u) != 0u);
        state.hdr_enabled =
            state.hdr_supported &&
            (color2.activeColorMode == kAdvancedColorModeHdr || (color2.value & 0x20u) != 0u);
        state.wcg_supported = !limited_by_policy && ((color2.value & 0x40u) != 0u);
        state.wcg_enabled =
            state.wcg_supported &&
            (color2.activeColorMode == kAdvancedColorModeWcg || (color2.value & 0x80u) != 0u);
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
        state.hdr_supported = !force_disabled && !wcg_enforced && ((color1.value & 0x1u) != 0u);
        state.hdr_enabled = state.hdr_supported && ((color1.value & 0x2u) != 0u);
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

    {
        const DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech = path.targetInfo.outputTechnology;
        const uint32_t raw_tech = static_cast<uint32_t>(tech);
        info.is_internal =
            (tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS) ||
            (tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED) ||
            (tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED) ||
            (tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL) ||
            (raw_tech != 0xFFFFFFFFu && (raw_tech & 0x80000000u) != 0u);
    }

    // Primary check from CCD source mode position
    if (path.sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
        path.sourceInfo.modeInfoIdx < ccd.modes.size() &&
        ccd.modes[path.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
        const auto& pos = ccd.modes[path.sourceInfo.modeInfoIdx].sourceMode.position;
        info.is_primary = (pos.x == 0 && pos.y == 0);
    }

    // 0. Native Preferred Resolution (DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE)
    {
        DISPLAYCONFIG_TARGET_PREFERRED_MODE pref_mode{};
        pref_mode.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
        pref_mode.header.size = sizeof(pref_mode);
        pref_mode.header.adapterId = path.targetInfo.adapterId;
        pref_mode.header.id = path.targetInfo.id;
        if (::DisplayConfigGetDeviceInfo(&pref_mode.header) == ERROR_SUCCESS &&
            pref_mode.width > 0u && pref_mode.height > 0u) {
            const bool is_rotated_90_270 =
                (info.orientation == DMDO_90 || info.orientation == DMDO_270);
            info.preferred_width = is_rotated_90_270 ? pref_mode.height : pref_mode.width;
            info.preferred_height = is_rotated_90_270 ? pref_mode.width : pref_mode.height;
        }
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

    // 2. HDR & Auto Color Management (ACM / WCG)
    {
        const DisplayColorQueryState color_state = QueryPathColorState(path);
        info.hdr_supported = color_state.hdr_supported;
        info.hdr_enabled = color_state.hdr_enabled;
        info.wcg_supported = color_state.wcg_supported;
        info.wcg_enabled = color_state.wcg_enabled;
    }

    // 2.5 Display Color Profiles (independent SDR and HDR profile lists via WCS / mscms.dll)
    {
        const MscmsApi& api = GetMscmsApi();
        if (api.CanQueryDisplayProfiles()) {
            DWORD scope = kWcsScopeSystemWide;
            if (SUCCEEDED(api.get_display_user_scope(
                    path.targetInfo.adapterId, path.sourceInfo.id, &scope))) {
                const std::wstring mon_dev_id = ResolveMonitorWcsDeviceId(gdi_device_name);
                QueryDisplayColorProfileGroup(
                    api,
                    scope,
                    mon_dev_id,
                    path.targetInfo.adapterId,
                    path.sourceInfo.id,
                    false,
                    !info.hdr_enabled,
                    info.sdr_color_profiles,
                    info.default_sdr_color_profile_file,
                    info.default_sdr_color_profile_name);
                if (info.hdr_supported) {
                    QueryDisplayColorProfileGroup(
                        api,
                        scope,
                        mon_dev_id,
                        path.targetInfo.adapterId,
                        path.sourceInfo.id,
                        true,
                        info.hdr_enabled,
                        info.hdr_color_profiles,
                        info.default_hdr_color_profile_file,
                        info.default_hdr_color_profile_name);
                }
            }
        }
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
    const DisplayColorQueryState color_state = QueryPathColorState(path);
    if (!color_state.hdr_supported) {
        return false;
    }
    if (color_state.hdr_enabled == enabled) {
        return true;
    }

    if (color_state.used_v2) {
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

bool SetDisplayWcgEnabled(std::wstring_view gdi_device_name, bool enabled) {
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
    const DisplayColorQueryState color_state = QueryPathColorState(path);
    if (!color_state.used_v2 || !color_state.wcg_supported || color_state.hdr_enabled) {
        return false;
    }
    if (color_state.wcg_enabled == enabled) {
        return true;
    }

    DisplayConfigSetWcgStateLocal wcg_set{};
    wcg_set.header.type =
        static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kDisplayConfigDeviceInfoSetWcgState);
    wcg_set.header.size = sizeof(wcg_set);
    wcg_set.header.adapterId = path.targetInfo.adapterId;
    wcg_set.header.id = path.targetInfo.id;
    wcg_set.value = enabled ? 1u : 0u;
    return ::DisplayConfigSetDeviceInfo(&wcg_set.header) == ERROR_SUCCESS;
}

bool SetDisplayColorProfileDefault(
    std::wstring_view gdi_device_name,
    std::wstring_view profile_file_name,
    bool is_hdr_profile) {
    if (gdi_device_name.empty() || profile_file_name.empty()) {
        return false;
    }
    const MscmsApi& api = GetMscmsApi();
    if (!api.CanModifyDisplayProfiles()) {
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
    if (!EnsureDisplayPerUserColorScope(
            api, gdi_device_name, path.targetInfo.adapterId, path.sourceInfo.id)) {
        return false;
    }

    const DWORD sub_type = is_hdr_profile
        ? kColorProfileSubTypeExtendedDisplay
        : kColorProfileSubTypeStandardDisplay;
    const std::wstring name_str(profile_file_name);
    if (FAILED(api.set_display_default_association(
            kWcsScopeCurrentUser,
            name_str.c_str(),
            kColorProfileTypeIcc,
            sub_type,
            path.targetInfo.adapterId,
            path.sourceInfo.id))) {
        return false;
    }
    RefreshDisplayColorCalibration(api);
    return true;
}

bool AddDisplayColorProfileAssociation(
    std::wstring_view gdi_device_name,
    std::wstring_view profile_file_or_path,
    bool is_hdr_profile,
    bool set_as_default) {
    if (gdi_device_name.empty() || profile_file_or_path.empty()) {
        return false;
    }
    const MscmsApi& api = GetMscmsApi();
    if (!api.CanModifyDisplayProfiles()) {
        return false;
    }

    std::wstring installed_name;
    const bool looks_like_path =
        (profile_file_or_path.find(L'\\') != std::wstring_view::npos) ||
        (profile_file_or_path.find(L'/') != std::wstring_view::npos);
    if (looks_like_path) {
        if (!IsSupportedIccExtension(profile_file_or_path) || api.install_color_profile == nullptr) {
            return false;
        }
        const std::wstring full_path(profile_file_or_path);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(full_path, ec)) {
            return false;
        }
        if (api.install_color_profile(nullptr, full_path.c_str()) == FALSE) {
            return false;
        }
        installed_name = std::filesystem::path(full_path).filename().wstring();
    } else {
        installed_name.assign(profile_file_or_path);
    }
    if (installed_name.empty()) {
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
    if (!EnsureDisplayPerUserColorScope(
            api, gdi_device_name, path.targetInfo.adapterId, path.sourceInfo.id)) {
        return false;
    }

    const BOOL is_adv_color = is_hdr_profile ? TRUE : FALSE;
    const HRESULT hr_add = api.add_display_association(
        kWcsScopeCurrentUser,
        installed_name.c_str(),
        path.targetInfo.adapterId,
        path.sourceInfo.id,
        set_as_default ? TRUE : FALSE,
        is_adv_color);
    if (FAILED(hr_add)) {
        return false;
    }

    if (set_as_default) {
        const DWORD sub_type = is_hdr_profile
            ? kColorProfileSubTypeExtendedDisplay
            : kColorProfileSubTypeStandardDisplay;
        (void)api.set_display_default_association(
            kWcsScopeCurrentUser,
            installed_name.c_str(),
            kColorProfileTypeIcc,
            sub_type,
            path.targetInfo.adapterId,
            path.sourceInfo.id);
    }
    RefreshDisplayColorCalibration(api);
    return true;
}

bool RemoveDisplayColorProfileAssociation(
    std::wstring_view gdi_device_name,
    std::wstring_view profile_file_name,
    bool is_hdr_profile) {
    if (gdi_device_name.empty() || profile_file_name.empty()) {
        return false;
    }
    const MscmsApi& api = GetMscmsApi();
    if (!api.CanModifyDisplayProfiles()) {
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
    if (!EnsureDisplayPerUserColorScope(
            api, gdi_device_name, path.targetInfo.adapterId, path.sourceInfo.id)) {
        return false;
    }

    const BOOL is_adv_color = is_hdr_profile ? TRUE : FALSE;
    const std::wstring name_str(profile_file_name);
    if (FAILED(api.remove_display_association(
            kWcsScopeCurrentUser,
            name_str.c_str(),
            path.targetInfo.adapterId,
            path.sourceInfo.id,
            is_adv_color))) {
        return false;
    }
    RefreshDisplayColorCalibration(api);
    return true;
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

    SYSTEM_POWER_CAPABILITIES pwr_caps{};
    if (::GetPwrCapabilities(&pwr_caps) != FALSE) {
        snap.lid_present = (pwr_caps.LidPresent != FALSE);
        snap.hibernate_supported =
            (pwr_caps.SystemS4 != FALSE && pwr_caps.HiberFilePresent != FALSE);
    }

    GUID* active_scheme = nullptr;
    if (::PowerGetActiveScheme(nullptr, &active_scheme) == ERROR_SUCCESS &&
        active_scheme != nullptr) {
        snap.active_scheme_is_balanced = GuidsEqual(*active_scheme, kGuidSchemeBalanced);
        DWORD name_bytes = 0;
        if (::PowerReadFriendlyName(nullptr, active_scheme, nullptr, nullptr, nullptr, &name_bytes) ==
                ERROR_SUCCESS &&
            name_bytes >= sizeof(wchar_t)) {
            std::wstring name_buf((name_bytes + sizeof(wchar_t) - 1u) / sizeof(wchar_t), L'\0');
            DWORD buf_bytes = static_cast<DWORD>(name_buf.size() * sizeof(wchar_t));
            if (::PowerReadFriendlyName(
                    nullptr,
                    active_scheme,
                    nullptr,
                    nullptr,
                    reinterpret_cast<PUCHAR>(name_buf.data()),
                    &buf_bytes) == ERROR_SUCCESS) {
                name_buf.resize(buf_bytes / sizeof(wchar_t));
                while (!name_buf.empty() && name_buf.back() == L'\0') {
                    name_buf.pop_back();
                }
                snap.active_scheme_name = std::move(name_buf);
            }
        }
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
        if (::PowerReadACValueIndex(
                nullptr, active_scheme, &kGuidSystemButtonsSubgroup, &kGuidPowerButtonAction, &val) ==
            ERROR_SUCCESS) {
            snap.power_button_supported = true;
            snap.ac_power_button_action = PowerButtonActionFromIndex(val);
        }
        if (::PowerReadDCValueIndex(
                nullptr, active_scheme, &kGuidSystemButtonsSubgroup, &kGuidPowerButtonAction, &val) ==
            ERROR_SUCCESS) {
            snap.power_button_supported = true;
            snap.dc_power_button_action = PowerButtonActionFromIndex(val);
        }
        if (snap.lid_present) {
            if (::PowerReadACValueIndex(
                    nullptr, active_scheme, &kGuidSystemButtonsSubgroup, &kGuidLidCloseAction, &val) ==
                ERROR_SUCCESS) {
                snap.ac_lid_close_action = PowerButtonActionFromIndex(val);
            }
            if (::PowerReadDCValueIndex(
                    nullptr, active_scheme, &kGuidSystemButtonsSubgroup, &kGuidLidCloseAction, &val) ==
                ERROR_SUCCESS) {
                snap.dc_lid_close_action = PowerButtonActionFromIndex(val);
            }
        }
        if (::PowerReadACValueIndex(
                nullptr, active_scheme, &kGuidNoSubgroup, &kGuidConsoleLock, &val) ==
            ERROR_SUCCESS) {
            snap.console_lock_supported = true;
            snap.ac_console_lock = (val != 0u);
        }
        if (::PowerReadDCValueIndex(
                nullptr, active_scheme, &kGuidNoSubgroup, &kGuidConsoleLock, &val) ==
            ERROR_SUCCESS) {
            snap.console_lock_supported = true;
            snap.dc_console_lock = (val != 0u);
        }
        if (::PowerReadDCValueIndex(
                nullptr, active_scheme, &kGuidEnergySaverSubgroup, &kGuidEnergySaverBatteryThreshold, &val) ==
            ERROR_SUCCESS) {
            snap.energy_saver_threshold_supported = true;
            snap.energy_saver_threshold_percent = (std::min<uint32_t>)(100u, val);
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

bool SetPowerButtonAction(bool on_battery, PowerButtonAction action) {
    return WritePowerTimeoutSeconds(
        kGuidSystemButtonsSubgroup,
        kGuidPowerButtonAction,
        on_battery,
        static_cast<uint32_t>(action));
}

bool SetLidCloseAction(bool on_battery, PowerButtonAction action) {
    return WritePowerTimeoutSeconds(
        kGuidSystemButtonsSubgroup,
        kGuidLidCloseAction,
        on_battery,
        static_cast<uint32_t>(action));
}

uint32_t QueryEnergySaverBatteryThresholdPercent() {
    GUID* active_scheme = nullptr;
    if (::PowerGetActiveScheme(nullptr, &active_scheme) != ERROR_SUCCESS ||
        active_scheme == nullptr) {
        return 0u;
    }
    DWORD val = 0u;
    uint32_t result = 0u;
    if (::PowerReadDCValueIndex(
            nullptr, active_scheme, &kGuidEnergySaverSubgroup, &kGuidEnergySaverBatteryThreshold, &val) ==
        ERROR_SUCCESS) {
        result = (std::min<uint32_t>)(100u, val);
    }
    ::LocalFree(active_scheme);
    return result;
}

bool SetEnergySaverBatteryThresholdPercent(uint32_t percent) {
    const uint32_t clamped = (std::min<uint32_t>)(100u, percent);
    return WritePowerTimeoutSeconds(
        kGuidEnergySaverSubgroup,
        kGuidEnergySaverBatteryThreshold,
        /*on_battery=*/true,
        clamped);
}

bool SetConsoleLockOnWake(
    bool on_battery,
    bool require_signin,
    bool* out_user_cancelled) {
    if (out_user_cancelled != nullptr) {
        *out_user_cancelled = false;
    }

    GUID* active_scheme = nullptr;
    if (::PowerGetActiveScheme(nullptr, &active_scheme) != ERROR_SUCCESS ||
        active_scheme == nullptr) {
        return false;
    }

    const DWORD target_val = require_signin ? 1u : 0u;
    const DWORD write_rc = on_battery
                               ? ::PowerWriteDCValueIndex(
                                     nullptr, active_scheme, &kGuidNoSubgroup, &kGuidConsoleLock, target_val)
                               : ::PowerWriteACValueIndex(
                                     nullptr, active_scheme, &kGuidNoSubgroup, &kGuidConsoleLock, target_val);
    if (write_rc == ERROR_SUCCESS) {
        const bool ok = (::PowerSetActiveScheme(nullptr, active_scheme) == ERROR_SUCCESS);
        ::LocalFree(active_scheme);
        return ok;
    }

    // CONSOLELOCK is protected by Windows power ACLs against Medium-IL writes (ERROR_ACCESS_DENIED).
    // Fall back to a hidden elevated powercfg call targeting the exact active scheme GUID.
    if (write_rc != ERROR_ACCESS_DENIED) {
        ::LocalFree(active_scheme);
        return false;
    }

    wchar_t guid_buf[64]{};
    const int guid_len = ::StringFromGUID2(*active_scheme, guid_buf, 64);
    ::LocalFree(active_scheme);
    if (guid_len <= 2) {
        return false;
    }
    // Strip surrounding '{' and '}' for powercfg.
    std::wstring scheme_guid(guid_buf + 1, static_cast<size_t>(guid_len - 3));

    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    std::wstring sys_prefix = (n > 0 && n < MAX_PATH) ? std::wstring(sys_dir, n) : L"C:\\Windows\\System32";
    if (!sys_prefix.empty() && sys_prefix.back() != L'\\') {
        sys_prefix.push_back(L'\\');
    }
    const std::wstring cmd_exe = sys_prefix + L"cmd.exe";
    const std::wstring powercfg_exe = sys_prefix + L"powercfg.exe";
    const wchar_t* verb = on_battery ? L"/setdcvalueindex" : L"/setacvalueindex";
    const std::wstring params = std::format(
        L"/c \"\"{}\" {} {} SUB_NONE CONSOLELOCK {} && \"{}\" /setactive {}\"",
        powercfg_exe,
        verb,
        scheme_guid,
        target_val,
        powercfg_exe,
        scheme_guid);

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = cmd_exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (::ShellExecuteExW(&sei) == FALSE || sei.hProcess == nullptr) {
        if (::GetLastError() == ERROR_CANCELLED && out_user_cancelled != nullptr) {
            *out_user_cancelled = true;
        }
        return false;
    }
    const DWORD wait_rc = ::WaitForSingleObject(sei.hProcess, 30000);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
    }
    ::CloseHandle(sei.hProcess);
    return wait_rc == WAIT_OBJECT_0 && exit_code == 0;
}

// ============================================================================
// (C) Precision Touchpad Parameters (SPI + RawInput/Registry Fallback)
// ============================================================================

namespace {

constexpr UINT kSpiGetTouchpadParameters = 0x00AEu;
constexpr UINT kSpiSetTouchpadParameters = 0x00AFu;

constexpr wchar_t kTouchpadRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad";
constexpr wchar_t kTouchpadStatusRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad\\Status";

#ifndef TOUCHPAD_PARAMETERS_VERSION_1
constexpr UINT TOUCHPAD_PARAMETERS_VERSION_1 = 1u;
enum TOUCHPAD_SENSITIVITY_LEVEL {
    TOUCHPAD_SENSITIVITY_LEVEL_MOST_SENSITIVE = 0,
    TOUCHPAD_SENSITIVITY_LEVEL_HIGH_SENSITIVITY = 1,
    TOUCHPAD_SENSITIVITY_LEVEL_MEDIUM_SENSITIVITY = 2,
    TOUCHPAD_SENSITIVITY_LEVEL_LOW_SENSITIVITY = 3,
    TOUCHPAD_SENSITIVITY_LEVEL_LEAST_SENSITIVE = 4,
};
struct TOUCHPAD_PARAMETERS_V1 {
    UINT versionNumber;
    UINT maxSupportedContacts;
    UINT legacyTouchpadFeatures;
    BOOL touchpadPresent : 1;
    BOOL legacyTouchpadPresent : 1;
    BOOL externalMousePresent : 1;
    BOOL touchpadEnabled : 1;
    BOOL touchpadActive : 1;
    BOOL feedbackSupported : 1;
    BOOL clickForceSupported : 1;
    BOOL Reserved1 : 25;
    BOOL allowActiveWhenMousePresent : 1;
    BOOL feedbackEnabled : 1;
    BOOL tapEnabled : 1;
    BOOL tapAndDragEnabled : 1;
    BOOL twoFingerTapEnabled : 1;
    BOOL rightClickZoneEnabled : 1;
    BOOL mouseAccelSettingHonored : 1;
    BOOL panEnabled : 1;
    BOOL zoomEnabled : 1;
    BOOL scrollDirectionReversed : 1;
    BOOL Reserved2 : 22;
    TOUCHPAD_SENSITIVITY_LEVEL sensitivityLevel;
    UINT cursorSpeed;
    UINT feedbackIntensity;
    UINT clickForceSensitivity;
    UINT rightClickZoneWidth;
    UINT rightClickZoneHeight;
};
#endif

// BOOL is signed int; in a 1-bit signed bitfield (BOOL : 1), bit 1 is -1 and bit 0 is 0.
// Using -1 / 0 sets the exact single bit in memory cleanly without MSVC /W4 C4463 warnings.
[[nodiscard]] constexpr BOOL ToSignedBitBool(bool value) noexcept {
    return value ? -1 : 0;
}

[[nodiscard]] bool ReadRegDwordHkcu(
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD& out_value) noexcept {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    DWORD type = 0;
    const LSTATUS rc = ::RegGetValueW(
        HKEY_CURRENT_USER, subkey, value_name, RRF_RT_REG_DWORD, &type, &val, &cb);
    if (rc != ERROR_SUCCESS) {
        return false;
    }
    out_value = val;
    return true;
}

[[nodiscard]] bool WriteRegDwordHkcu(
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD value) noexcept {
    HKEY hkey = nullptr;
    const LSTATUS open_rc = ::RegCreateKeyExW(
        HKEY_CURRENT_USER,
        subkey,
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE,
        nullptr,
        &hkey,
        nullptr);
    if (open_rc != ERROR_SUCCESS || hkey == nullptr) {
        return false;
    }
    const LSTATUS set_rc = ::RegSetValueExW(
        hkey,
        value_name,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&value),
        sizeof(value));
    ::RegCloseKey(hkey);
    return set_rc == ERROR_SUCCESS;
}

[[nodiscard]] bool DetectPrecisionTouchpadViaRawInput() noexcept {
    UINT device_count = 0;
    if (::GetRawInputDeviceList(nullptr, &device_count, sizeof(RAWINPUTDEVICELIST)) != 0u ||
        device_count == 0u) {
        return false;
    }
    std::vector<RAWINPUTDEVICELIST> devices(device_count);
    const UINT actual = ::GetRawInputDeviceList(
        devices.data(), &device_count, sizeof(RAWINPUTDEVICELIST));
    if (actual == static_cast<UINT>(-1)) {
        return false;
    }
    devices.resize(actual);
    for (const auto& dev : devices) {
        if (dev.dwType != RIM_TYPEHID) {
            continue;
        }
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT info_size = sizeof(info);
        if (::GetRawInputDeviceInfoW(dev.hDevice, RIDI_DEVICEINFO, &info, &info_size) ==
            static_cast<UINT>(-1)) {
            continue;
        }
        if (info.dwType == RIM_TYPEHID &&
            info.hid.usUsagePage == 0x0Du &&
            info.hid.usUsage == 0x05u) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// (D) Printers & Scanners Internal Helpers (Lazy winspool.drv + Read-Only SCM)
// ============================================================================

using PfnGetDefaultPrinterW = BOOL(WINAPI*)(LPWSTR pszBuffer, LPDWORD pcchBuffer);
using PfnSetDefaultPrinterW = BOOL(WINAPI*)(LPCWSTR pszPrinter);
using PfnEnumPrintersW = BOOL(WINAPI*)(
    DWORD Flags,
    LPWSTR Name,
    DWORD Level,
    LPBYTE pPrinterEnum,
    DWORD cbBuf,
    LPDWORD pcbNeeded,
    LPDWORD pcReturned);
using PfnOpenPrinterW = BOOL(WINAPI*)(
    LPWSTR pPrinterName,
    LPHANDLE phPrinter,
    LPPRINTER_DEFAULTSW pDefault);
using PfnGetPrinterW = BOOL(WINAPI*)(
    HANDLE hPrinter,
    DWORD Level,
    LPBYTE pPrinter,
    DWORD cbBuf,
    LPDWORD pcbNeeded);
using PfnClosePrinter = BOOL(WINAPI*)(HANDLE hPrinter);

struct WinSpoolApi {
    PfnGetDefaultPrinterW get_default_printer = nullptr;
    PfnSetDefaultPrinterW set_default_printer = nullptr;
    PfnEnumPrintersW enum_printers = nullptr;
    PfnOpenPrinterW open_printer = nullptr;
    PfnGetPrinterW get_printer = nullptr;
    PfnClosePrinter close_printer = nullptr;
};

[[nodiscard]] const WinSpoolApi& GetWinSpoolApi() noexcept {
    static const WinSpoolApi s_api = []() noexcept -> WinSpoolApi {
        WinSpoolApi api{};
        HMODULE mod = ::LoadLibraryExW(L"winspool.drv", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod != nullptr) {
            api.get_default_printer = reinterpret_cast<PfnGetDefaultPrinterW>(
                ::GetProcAddress(mod, "GetDefaultPrinterW"));
            api.set_default_printer = reinterpret_cast<PfnSetDefaultPrinterW>(
                ::GetProcAddress(mod, "SetDefaultPrinterW"));
            api.enum_printers = reinterpret_cast<PfnEnumPrintersW>(
                ::GetProcAddress(mod, "EnumPrintersW"));
            api.open_printer = reinterpret_cast<PfnOpenPrinterW>(
                ::GetProcAddress(mod, "OpenPrinterW"));
            api.get_printer = reinterpret_cast<PfnGetPrinterW>(
                ::GetProcAddress(mod, "GetPrinterW"));
            api.close_printer = reinterpret_cast<PfnClosePrinter>(
                ::GetProcAddress(mod, "ClosePrinter"));
        }
        return api;
    }();
    return s_api;
}

[[nodiscard]] SpoolerServiceState QuerySpoolerServiceState() noexcept {
    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm == nullptr) {
        return SpoolerServiceState::Unknown;
    }

    SC_HANDLE svc = ::OpenServiceW(scm, L"Spooler", SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
    if (svc == nullptr) {
        ::CloseServiceHandle(scm);
        return SpoolerServiceState::Unknown;
    }

    SpoolerServiceState state = SpoolerServiceState::Stopped;
    SERVICE_STATUS_PROCESS ssp{};
    DWORD bytes_needed = 0;
    if (::QueryServiceStatusEx(
            svc,
            SC_STATUS_PROCESS_INFO,
            reinterpret_cast<LPBYTE>(&ssp),
            sizeof(ssp),
            &bytes_needed) != FALSE &&
        ssp.dwCurrentState == SERVICE_RUNNING) {
        state = SpoolerServiceState::Running;
    } else {
        DWORD cfg_bytes = 0;
        (void)::QueryServiceConfigW(svc, nullptr, 0, &cfg_bytes);
        if (cfg_bytes > 0u) {
            std::vector<BYTE> cfg_buf(cfg_bytes);
            auto* cfg = reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(cfg_buf.data());
            if (::QueryServiceConfigW(svc, cfg, cfg_bytes, &cfg_bytes) != FALSE &&
                cfg->dwStartType == SERVICE_DISABLED) {
                state = SpoolerServiceState::Disabled;
            }
        }
    }

    ::CloseServiceHandle(svc);
    ::CloseServiceHandle(scm);
    return state;
}

[[nodiscard]] bool IsValidPrinterName(std::wstring_view name) noexcept {
    if (name.empty()) {
        return false;
    }
    for (wchar_t ch : name) {
        if (ch == L'"' || ch == L'\r' || ch == L'\n' || ch == L'\0') {
            return false;
        }
    }
    return true;
}

} // namespace

TouchpadSettingsSnapshot QueryTouchpadSettings() {
    TouchpadSettingsSnapshot snap{};

    TOUCHPAD_PARAMETERS_V1 params{};
    params.versionNumber = TOUCHPAD_PARAMETERS_VERSION_1;
    if (::SystemParametersInfoW(kSpiGetTouchpadParameters, sizeof(params), &params, 0) != FALSE) {
        snap.spi_supported = true;
        snap.present = (params.touchpadPresent != 0) || (params.legacyTouchpadPresent != 0);
        snap.enabled = (params.touchpadEnabled != 0);
        snap.allow_active_when_mouse_present = (params.allowActiveWhenMousePresent != 0);
        snap.tap_enabled = (params.tapEnabled != 0);
        snap.tap_and_drag_enabled = (params.tapAndDragEnabled != 0);
        snap.two_finger_tap_enabled = (params.twoFingerTapEnabled != 0);
        snap.pan_enabled = (params.panEnabled != 0);
        snap.zoom_enabled = (params.zoomEnabled != 0);
        snap.scroll_direction_reversed = (params.scrollDirectionReversed != 0);
        snap.sensitivity_level = std::clamp<uint32_t>(
            static_cast<uint32_t>(params.sensitivityLevel), 0u, 4u);
        snap.cursor_speed = std::clamp<uint32_t>(params.cursorSpeed, 1u, 20u);
        snap.feedback_supported = (params.feedbackSupported != 0);
        snap.feedback_enabled = snap.feedback_supported && (params.feedbackEnabled != 0);
        return snap;
    }

    // Fallback path for Windows 11 22H2 / 23H2 builds without SPI_GETTOUCHPADPARAMETERS
    snap.spi_supported = false;
    snap.present = DetectPrecisionTouchpadViaRawInput();
    if (!snap.present) {
        return snap;
    }

    DWORD val = 0;
    if (ReadRegDwordHkcu(kTouchpadStatusRegSubKey, L"Enabled", val)) {
        snap.enabled = (val != 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"LeaveOnWithMouse", val)) {
        snap.allow_active_when_mouse_present = (val != 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"TapsEnabled", val)) {
        snap.tap_enabled = (val != 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"TapAndDrag", val)) {
        snap.tap_and_drag_enabled = (val != 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"TwoFingerTapEnabled", val)) {
        snap.two_finger_tap_enabled = (val != 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"PanEnabled", val)) {
        snap.pan_enabled = (val != 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"ZoomEnabled", val)) {
        snap.zoom_enabled = (val != 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"ScrollDirection", val)) {
        // Registry: 1 = down motion scrolls up (Win default), 0 = down motion scrolls down (reversed)
        snap.scroll_direction_reversed = (val == 0u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"AAPThreshold", val)) {
        snap.sensitivity_level = std::clamp<uint32_t>(val, 0u, 4u);
    }
    if (ReadRegDwordHkcu(kTouchpadRegSubKey, L"CursorSpeed", val)) {
        snap.cursor_speed = std::clamp<uint32_t>(val, 1u, 20u);
    }

    return snap;
}

bool ApplyTouchpadSettings(const TouchpadSettingsSnapshot& next) {
    TOUCHPAD_PARAMETERS_V1 params{};
    params.versionNumber = TOUCHPAD_PARAMETERS_VERSION_1;
    if (::SystemParametersInfoW(kSpiGetTouchpadParameters, sizeof(params), &params, 0) != FALSE) {
        // Note: touchpadEnabled is a read-only status bit ignored by SPI_SETTOUCHPADPARAMETERS.
        params.allowActiveWhenMousePresent = ToSignedBitBool(next.allow_active_when_mouse_present);
        params.tapEnabled = ToSignedBitBool(next.tap_enabled);
        params.tapAndDragEnabled = ToSignedBitBool(next.tap_and_drag_enabled);
        params.twoFingerTapEnabled = ToSignedBitBool(next.two_finger_tap_enabled);
        params.panEnabled = ToSignedBitBool(next.pan_enabled);
        params.zoomEnabled = ToSignedBitBool(next.zoom_enabled);
        params.scrollDirectionReversed = ToSignedBitBool(next.scroll_direction_reversed);
        params.sensitivityLevel = static_cast<TOUCHPAD_SENSITIVITY_LEVEL>(
            std::clamp<uint32_t>(next.sensitivity_level, 0u, 4u));
        params.cursorSpeed = std::clamp<uint32_t>(next.cursor_speed, 1u, 20u);
        if (params.feedbackSupported != 0) {
            params.feedbackEnabled = ToSignedBitBool(next.feedback_enabled);
        }

        const BOOL spi_ok = ::SystemParametersInfoW(
            kSpiSetTouchpadParameters,
            sizeof(params),
            &params,
            SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);

        return spi_ok != FALSE;
    }

    // Fallback registry path (Windows 11 22H2 / 23H2)
    bool ok = true;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey,
             L"LeaveOnWithMouse",
             next.allow_active_when_mouse_present ? 0xFFFFFFFFu : 0u) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey, L"TapsEnabled", next.tap_enabled ? 0xFFFFFFFFu : 0u) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey, L"TapAndDrag", next.tap_and_drag_enabled ? 0xFFFFFFFFu : 0u) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey,
             L"TwoFingerTapEnabled",
             next.two_finger_tap_enabled ? 0xFFFFFFFFu : 0u) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey, L"PanEnabled", next.pan_enabled ? 0xFFFFFFFFu : 0u) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey, L"ZoomEnabled", next.zoom_enabled ? 0xFFFFFFFFu : 0u) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey, L"ScrollDirection", next.scroll_direction_reversed ? 0u : 1u) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey,
             L"AAPThreshold",
             std::clamp<uint32_t>(next.sensitivity_level, 0u, 4u)) &&
         ok;
    ok = WriteRegDwordHkcu(
             kTouchpadRegSubKey,
             L"CursorSpeed",
             std::clamp<uint32_t>(next.cursor_speed, 1u, 20u)) &&
         ok;

    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"PrecisionTouchPad"));
    return ok;
}

// ============================================================================
// (D) Printers & Scanners
// ============================================================================

PrintersSnapshot QueryPrintersSnapshot() {
    PrintersSnapshot snap{};
    snap.spooler_state = QuerySpoolerServiceState();
    if (snap.spooler_state != SpoolerServiceState::Running) {
        return snap;
    }

    const auto& api = GetWinSpoolApi();
    if (api.enum_printers == nullptr) {
        return snap;
    }

    // 1. Default printer name
    std::wstring default_printer_name;
    if (api.get_default_printer != nullptr) {
        DWORD name_chars = 0;
        (void)api.get_default_printer(nullptr, &name_chars);
        if (name_chars > 1u) {
            std::wstring buf(name_chars, L'\0');
            if (api.get_default_printer(buf.data(), &name_chars) != FALSE) {
                const size_t nul_pos = buf.find(L'\0');
                if (nul_pos != std::wstring::npos) {
                    buf.resize(nul_pos);
                }
                default_printer_name = std::move(buf);
            }
        }
    }

    // 2. Fast registry-backed enumeration (PRINTER_INFO_4W never stalls on offline network printers)
    constexpr DWORD kEnumFlags = PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS;
    DWORD bytes_needed = 0;
    DWORD returned_count = 0;
    (void)api.enum_printers(kEnumFlags, nullptr, 4u, nullptr, 0u, &bytes_needed, &returned_count);
    if (bytes_needed == 0u) {
        return snap;
    }

    std::vector<BYTE> enum_buf(bytes_needed);
    if (api.enum_printers(
            kEnumFlags,
            nullptr,
            4u,
            enum_buf.data(),
            bytes_needed,
            &bytes_needed,
            &returned_count) == FALSE ||
        returned_count == 0u) {
        return snap;
    }

    const auto* entries4 = reinterpret_cast<const PRINTER_INFO_4W*>(enum_buf.data());
    snap.printers.reserve(returned_count);

    for (DWORD i = 0; i < returned_count; ++i) {
        const auto& p4 = entries4[i];
        if (p4.pPrinterName == nullptr || p4.pPrinterName[0] == L'\0') {
            continue;
        }

        PrinterEntry item{};
        item.name = p4.pPrinterName;
        item.is_default = !default_printer_name.empty() &&
            EqualsIgnoreCaseWide(item.name, default_printer_name);

        const bool is_local = (p4.Attributes & PRINTER_ATTRIBUTE_LOCAL) != 0u;
        const bool is_network = (p4.Attributes & PRINTER_ATTRIBUTE_NETWORK) != 0u;
        item.is_network = is_network;

        // Enrich local non-network printers via PRINTER_INFO_2W (fast local query)
        if (is_local && !is_network &&
            api.open_printer != nullptr &&
            api.get_printer != nullptr &&
            api.close_printer != nullptr) {
            std::wstring mutable_name = item.name;
            HANDLE h_printer = nullptr;
            if (api.open_printer(mutable_name.data(), &h_printer, nullptr) != FALSE &&
                h_printer != nullptr) {
                DWORD p2_bytes = 0;
                (void)api.get_printer(h_printer, 2u, nullptr, 0u, &p2_bytes);
                if (p2_bytes >= sizeof(PRINTER_INFO_2W)) {
                    std::vector<BYTE> p2_buf(p2_bytes);
                    if (api.get_printer(h_printer, 2u, p2_buf.data(), p2_bytes, &p2_bytes) !=
                        FALSE) {
                        const auto* p2 = reinterpret_cast<const PRINTER_INFO_2W*>(p2_buf.data());
                        if (p2->pDriverName != nullptr) {
                            item.driver_name = p2->pDriverName;
                        }
                        if (p2->pPortName != nullptr) {
                            item.port_name = p2->pPortName;
                        }
                        item.status = p2->Status;
                        item.jobs_count = p2->cJobs;
                        item.is_offline =
                            ((p2->Attributes & PRINTER_ATTRIBUTE_WORK_OFFLINE) != 0u) ||
                            ((p2->Status & PRINTER_STATUS_OFFLINE) != 0u);
                    }
                }
                (void)api.close_printer(h_printer);
            }
        }

        snap.printers.push_back(std::move(item));
    }

    std::sort(
        snap.printers.begin(),
        snap.printers.end(),
        [](const PrinterEntry& a, const PrinterEntry& b) noexcept {
            if (a.is_default != b.is_default) {
                return a.is_default;
            }
            return ::_wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
        });

    return snap;
}

bool SetDefaultPrinterByName(std::wstring_view printer_name) {
    if (!IsValidPrinterName(printer_name)) {
        return false;
    }
    if (QuerySpoolerServiceState() != SpoolerServiceState::Running) {
        return false;
    }
    const auto& api = GetWinSpoolApi();
    if (api.set_default_printer == nullptr) {
        return false;
    }
    const std::wstring name(printer_name);
    return api.set_default_printer(name.c_str()) != FALSE;
}

void LaunchPrinterAddWizard() {
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = L"printui.dll,PrintUIEntryDPIAware /il";
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchPrinterQueue(std::wstring_view printer_name) {
    if (!IsValidPrinterName(printer_name)) {
        return;
    }
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = std::format(L"printui.dll,PrintUIEntryDPIAware /o /n \"{}\"", printer_name);
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchPrinterPreferences(std::wstring_view printer_name) {
    if (!IsValidPrinterName(printer_name)) {
        return;
    }
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = std::format(L"printui.dll,PrintUIEntryDPIAware /e /n \"{}\"", printer_name);
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchPrinterProperties(std::wstring_view printer_name) {
    if (!IsValidPrinterName(printer_name)) {
        return;
    }
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = std::format(L"printui.dll,PrintUIEntryDPIAware /p /n \"{}\"", printer_name);
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchScannerWizard() {
    LaunchRequest req{};
    req.target = L"wiaacmgr.exe";
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

uint32_t CountAvailableDisplayTargets() noexcept {
    for (int attempt = 0; attempt < 2; ++attempt) {
        UINT32 path_count = 0;
        UINT32 mode_count = 0;
        if (::GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &path_count, &mode_count) != ERROR_SUCCESS ||
            path_count == 0) {
            return 0;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(std::max<UINT32>(mode_count, 1u));
        const LONG qret = ::QueryDisplayConfig(
            QDC_ALL_PATHS,
            &path_count,
            paths.data(),
            &mode_count,
            modes.data(),
            nullptr);
        if (qret == ERROR_INSUFFICIENT_BUFFER) {
            continue;
        }
        if (qret != ERROR_SUCCESS) {
            return 0;
        }

        struct TargetKey {
            LONG high;
            DWORD low;
            UINT32 id;
            bool operator==(const TargetKey&) const noexcept = default;
        };
        std::vector<TargetKey> unique_targets;
        unique_targets.reserve(4);
        for (UINT32 i = 0; i < path_count; ++i) {
            const auto& ti = paths[i].targetInfo;
            if (!ti.targetAvailable) {
                continue;
            }
            const TargetKey key{ti.adapterId.HighPart, ti.adapterId.LowPart, ti.id};
            if (std::find(unique_targets.begin(), unique_targets.end(), key) == unique_targets.end()) {
                unique_targets.push_back(key);
            }
        }
        return static_cast<uint32_t>(unique_targets.size());
    }
    return 0;
}

DisplayTopologyMode QueryDisplayTopologyMode() noexcept {
    if (CountAvailableDisplayTargets() == 1) {
        return DisplayTopologyMode::Internal;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        UINT32 path_count = 0;
        UINT32 mode_count = 0;
        if (::GetDisplayConfigBufferSizes(QDC_DATABASE_CURRENT, &path_count, &mode_count) != ERROR_SUCCESS ||
            path_count == 0) {
            break;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(std::max<UINT32>(mode_count, 1u));
        DISPLAYCONFIG_TOPOLOGY_ID current_topology = DISPLAYCONFIG_TOPOLOGY_INTERNAL;
        const LONG qret = ::QueryDisplayConfig(
            QDC_DATABASE_CURRENT,
            &path_count,
            paths.data(),
            &mode_count,
            modes.data(),
            &current_topology);
        if (qret == ERROR_INSUFFICIENT_BUFFER) {
            continue;
        }
        if (qret == ERROR_SUCCESS) {
            switch (current_topology) {
                case DISPLAYCONFIG_TOPOLOGY_CLONE:
                    return DisplayTopologyMode::Clone;
                case DISPLAYCONFIG_TOPOLOGY_EXTEND:
                    return DisplayTopologyMode::Extend;
                case DISPLAYCONFIG_TOPOLOGY_EXTERNAL:
                    return DisplayTopologyMode::External;
                case DISPLAYCONFIG_TOPOLOGY_INTERNAL:
                default:
                    return DisplayTopologyMode::Internal;
            }
        }
        break;
    }
    return DisplayTopologyMode::Internal;
}

uint32_t ToSetDisplayConfigFlag(DisplayTopologyMode mode) noexcept {
    switch (mode) {
        case DisplayTopologyMode::Clone:
            return SDC_APPLY | SDC_TOPOLOGY_CLONE;
        case DisplayTopologyMode::Extend:
            return SDC_APPLY | SDC_TOPOLOGY_EXTEND;
        case DisplayTopologyMode::External:
            return SDC_APPLY | SDC_TOPOLOGY_EXTERNAL;
        case DisplayTopologyMode::Internal:
        default:
            return SDC_APPLY | SDC_TOPOLOGY_INTERNAL;
    }
}

bool ApplyDisplayTopologyMode(DisplayTopologyMode mode) noexcept {
    if (mode != DisplayTopologyMode::Internal && CountAvailableDisplayTargets() <= 1u) {
        return false;
    }
    return ::SetDisplayConfig(0, nullptr, 0, nullptr, ToSetDisplayConfigFlag(mode)) == ERROR_SUCCESS;
}

} // namespace liteshell::os
