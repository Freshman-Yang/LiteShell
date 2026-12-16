#include "os/pch.h"
#include "os/services/InputSettingsService.h"

#include "common/ImeCompat.h"
#include "os/system/ProcessLauncher.h"

#include <msctf.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>

namespace liteshell::os {

namespace {

constexpr wchar_t kUserProfileSubKey[] = L"Control Panel\\International\\User Profile";
constexpr wchar_t kChsSettingsSubKey[] = L"Software\\Microsoft\\InputMethod\\Settings\\CHS";
constexpr wchar_t kChsPinyinCandSubKey[] = L"Software\\Microsoft\\InputMethod\\CandidateWindow\\CHS\\1";
constexpr wchar_t kChsWubiCandSubKey[] = L"Software\\Microsoft\\InputMethod\\CandidateWindow\\CHS\\2";

constexpr wchar_t kChsPinyinTipClsid[] = L"{81D4E9C9-1D3B-41BC-9E6C-4B40BF79E35E}";
constexpr wchar_t kChsPinyinProfileGuid[] = L"{FA550B04-5AD7-411F-A5AC-CA038EC515D7}";
constexpr wchar_t kChsWubiTipClsid[] = L"{6A498709-E00B-4C45-A018-8F9E4081AE40}";
constexpr wchar_t kChsWubiProfileGuid[] = L"{82590C13-F4DD-44F4-BA1D-8667246FDF8E}";

constexpr DWORD kLotDefault = 0x00000001u;
constexpr DWORD kLotDisabled = 0x00000002u;
constexpr DWORD kIlotUninstall = 0x00000001u;

constexpr WPARAM kImcGetConversionMode = 0x0001u;
constexpr WPARAM kImcSetConversionMode = 0x0002u;
constexpr WPARAM kImcGetOpenStatus = 0x0005u;
constexpr WPARAM kImcSetOpenStatus = 0x0006u;

#ifndef SPI_GETTHREADLOCALINPUTSETTINGS
constexpr UINT SPI_GETTHREADLOCALINPUTSETTINGS = 0x104Eu;
#endif
#ifndef SPI_SETTHREADLOCALINPUTSETTINGS
constexpr UINT SPI_SETTHREADLOCALINPUTSETTINGS = 0x104Fu;
#endif

// Microsoft input.dll structures (documented in input.h / Windows Deployment APIs)
struct LayoutOrTipProfileNative {
    DWORD dwProfileType;
    LANGID langid;
    CLSID clsid;
    GUID guidProfile;
    GUID catid;
    DWORD dwSubstituteLayout;
    DWORD dwFlags;
    WCHAR szId[MAX_PATH];
};

struct LayoutOrTipNative {
    DWORD dwFlags;
    WCHAR szId[MAX_PATH];
    WCHAR szName[MAX_PATH];
};

using FnEnumEnabledLayoutOrTip = UINT(WINAPI*)(
    LPCWSTR pszUserReg,
    LPCWSTR pszSystemReg,
    LPCWSTR pszSoftwareReg,
    LayoutOrTipProfileNative* pLayoutOrTipProfile,
    UINT uBufLength);

using FnEnumLayoutOrTipForSetup = UINT(WINAPI*)(
    LANGID langid,
    LayoutOrTipNative* pLayoutOrTip,
    UINT uBufLength,
    DWORD dwFlags);

using FnInstallLayoutOrTip = BOOL(WINAPI*)(LPCWSTR psz, DWORD dwFlags);
using FnSetDefaultLayoutOrTip = BOOL(WINAPI*)(LPCWSTR psz, DWORD dwFlags);

struct ScopedInputDll {
    HMODULE mod = nullptr;
    FnEnumEnabledLayoutOrTip enum_enabled = nullptr;
    FnEnumLayoutOrTipForSetup enum_setup = nullptr;
    FnInstallLayoutOrTip install_tip = nullptr;
    FnSetDefaultLayoutOrTip set_default = nullptr;

    ScopedInputDll() noexcept {
        mod = ::LoadLibraryExW(L"input.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod != nullptr) {
            enum_enabled = reinterpret_cast<FnEnumEnabledLayoutOrTip>(
                ::GetProcAddress(mod, "EnumEnabledLayoutOrTip"));
            enum_setup = reinterpret_cast<FnEnumLayoutOrTipForSetup>(
                ::GetProcAddress(mod, "EnumLayoutOrTipForSetup"));
            install_tip = reinterpret_cast<FnInstallLayoutOrTip>(
                ::GetProcAddress(mod, "InstallLayoutOrTip"));
            set_default = reinterpret_cast<FnSetDefaultLayoutOrTip>(
                ::GetProcAddress(mod, "SetDefaultLayoutOrTip"));
        }
    }

    ~ScopedInputDll() noexcept {
        if (mod != nullptr) {
            ::FreeLibrary(mod);
        }
    }

    ScopedInputDll(const ScopedInputDll&) = delete;
    ScopedInputDll& operator=(const ScopedInputDll&) = delete;
};

[[nodiscard]] std::wstring ToUpperAscii(std::wstring_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (wchar_t ch : sv) {
        out.push_back((ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - L'a' + L'A') : ch);
    }
    return out;
}

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const wchar_t ca = (a[i] >= L'A' && a[i] <= L'Z') ? static_cast<wchar_t>(a[i] + 32) : a[i];
        const wchar_t cb = (b[i] >= L'A' && b[i] <= L'Z') ? static_cast<wchar_t>(b[i] + 32) : b[i];
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ContainsIgnoreCaseAscii(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (EqualsIgnoreCaseAscii(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool ParseTipLangId(std::wstring_view tip_id, uint16_t& out_lang_id) noexcept {
    const size_t colon = tip_id.find(L':');
    if (colon == std::wstring_view::npos || colon == 0 || colon > 8) {
        return false;
    }
    uint32_t acc = 0;
    for (size_t i = 0; i < colon; ++i) {
        const wchar_t ch = tip_id[i];
        uint32_t digit = 0;
        if (ch >= L'0' && ch <= L'9') digit = static_cast<uint32_t>(ch - L'0');
        else if (ch >= L'a' && ch <= L'f') digit = static_cast<uint32_t>(ch - L'a' + 10);
        else if (ch >= L'A' && ch <= L'F') digit = static_cast<uint32_t>(ch - L'A' + 10);
        else return false;
        acc = (acc << 4u) | digit;
    }
    if (acc == 0 || acc > 0xFFFFu) {
        return false;
    }
    out_lang_id = static_cast<uint16_t>(acc);
    return true;
}

[[nodiscard]] std::wstring DefaultLanguageTagForLangId(uint16_t lang_id) {
    switch (lang_id) {
        case 0x0804: return L"zh-Hans-CN";
        case 0x0409: return L"en-US";
        case 0x0809: return L"en-GB";
        case 0x0404: return L"zh-Hant-TW";
        case 0x0C04: return L"zh-Hant-HK";
        case 0x0411: return L"ja";
        case 0x0412: return L"ko";
        case 0x0407: return L"de-DE";
        case 0x040C: return L"fr-FR";
        case 0x0C0A: return L"es-ES";
        case 0x0419: return L"ru-RU";
        default: break;
    }
    wchar_t locale_name[LOCALE_NAME_MAX_LENGTH]{};
    const LCID lcid = MAKELCID(lang_id, SORT_DEFAULT);
    if (::LCIDToLocaleName(lcid, locale_name, LOCALE_NAME_MAX_LENGTH, 0) > 0) {
        return std::wstring(locale_name);
    }
    return L"en-US";
}

[[nodiscard]] uint16_t LangIdForLanguageTag(std::wstring_view tag) noexcept {
    if (EqualsIgnoreCaseAscii(tag, L"zh-Hans-CN") || EqualsIgnoreCaseAscii(tag, L"zh-CN")) return 0x0804;
    if (EqualsIgnoreCaseAscii(tag, L"zh-Hant-TW") || EqualsIgnoreCaseAscii(tag, L"zh-TW")) return 0x0404;
    if (EqualsIgnoreCaseAscii(tag, L"zh-Hant-HK") || EqualsIgnoreCaseAscii(tag, L"zh-HK")) return 0x0C04;
    if (EqualsIgnoreCaseAscii(tag, L"en-US")) return 0x0409;
    if (EqualsIgnoreCaseAscii(tag, L"en-GB")) return 0x0809;
    if (EqualsIgnoreCaseAscii(tag, L"ja") || EqualsIgnoreCaseAscii(tag, L"ja-JP")) return 0x0411;
    if (EqualsIgnoreCaseAscii(tag, L"ko") || EqualsIgnoreCaseAscii(tag, L"ko-KR")) return 0x0412;
    std::wstring tag_z(tag);
    const LCID lcid = ::LocaleNameToLCID(tag_z.c_str(), LOCALE_ALLOW_NEUTRAL_NAMES);
    if (lcid != 0 && lcid != LOCALE_CUSTOM_UNSPECIFIED) {
        return LANGIDFROMLCID(lcid);
    }
    return 0;
}

[[nodiscard]] std::wstring ResolveLocalizedLanguageName(std::wstring_view tag, uint16_t lang_id) {
    std::wstring locale_query = !tag.empty() ? std::wstring(tag) : DefaultLanguageTagForLangId(lang_id);
    wchar_t buf[160]{};
    if (!locale_query.empty() &&
        ::GetLocaleInfoEx(locale_query.c_str(), LOCALE_SLOCALIZEDDISPLAYNAME, buf, static_cast<int>(std::size(buf))) > 0) {
        return std::wstring(buf);
    }
    if (lang_id != 0) {
        const std::wstring fallback_tag = DefaultLanguageTagForLangId(lang_id);
        if (::GetLocaleInfoEx(fallback_tag.c_str(), LOCALE_SLOCALIZEDDISPLAYNAME, buf, static_cast<int>(std::size(buf))) > 0) {
            return std::wstring(buf);
        }
    }
    return locale_query;
}

[[nodiscard]] bool ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* value_name, DWORD& out_val) noexcept {
    out_val = 0;
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val = 0;
    DWORD cb = sizeof(val);
    DWORD type = 0;
    const LSTATUS st = ::RegQueryValueExW(
        hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb);
    ::RegCloseKey(hkey);
    if (st == ERROR_SUCCESS && type == REG_DWORD && cb == sizeof(DWORD)) {
        out_val = val;
        return true;
    }
    return false;
}

[[nodiscard]] bool ReadRegString(HKEY root, const wchar_t* subkey, const wchar_t* value_name, std::wstring& out_val) {
    out_val.clear();
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    LSTATUS st = ::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || cb == 0 || cb > 32768u) {
        ::RegCloseKey(hkey);
        return false;
    }
    std::wstring buf((cb / sizeof(wchar_t)) + 1u, L'\0');
    st = ::RegQueryValueExW(
        hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cb);
    ::RegCloseKey(hkey);
    if (st != ERROR_SUCCESS) {
        return false;
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    out_val = std::move(buf);
    return true;
}

[[nodiscard]] std::vector<std::wstring> ReadUserProfileLanguageTags() {
    std::vector<std::wstring> tags;
    HKEY hup = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kUserProfileSubKey, 0, KEY_QUERY_VALUE, &hup) != ERROR_SUCCESS) {
        return tags;
    }
    DWORD type = 0;
    DWORD cb = 0;
    if (::RegQueryValueExW(hup, L"Languages", nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
        type == REG_MULTI_SZ && cb >= sizeof(wchar_t) && cb <= 16384u) {
        std::vector<wchar_t> buf((cb / sizeof(wchar_t)) + 2u, L'\0');
        DWORD read_cb = cb;
        if (::RegQueryValueExW(
                hup, L"Languages", nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &read_cb) == ERROR_SUCCESS &&
            type == REG_MULTI_SZ) {
            const wchar_t* p = buf.data();
            const wchar_t* end = buf.data() + (read_cb / sizeof(wchar_t));
            while (p < end && *p != L'\0') {
                std::wstring_view sv(p);
                tags.emplace_back(sv);
                p += sv.size() + 1u;
            }
        }
    }
    ::RegCloseKey(hup);
    return tags;
}

bool WriteUserProfileLanguageTags(const std::vector<std::wstring>& tags) {
    HKEY hup = nullptr;
    DWORD disp = 0;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kUserProfileSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hup,
            &disp) != ERROR_SUCCESS) {
        return false;
    }
    std::vector<wchar_t> multi;
    for (const auto& t : tags) {
        if (t.empty()) continue;
        multi.insert(multi.end(), t.begin(), t.end());
        multi.push_back(L'\0');
    }
    multi.push_back(L'\0');
    const LSTATUS st = ::RegSetValueExW(
        hup,
        L"Languages",
        0,
        REG_MULTI_SZ,
        reinterpret_cast<const BYTE*>(multi.data()),
        static_cast<DWORD>(multi.size() * sizeof(wchar_t)));
    ::RegCloseKey(hup);
    return st == ERROR_SUCCESS;
}

struct UserProfileTipRecord {
    std::wstring id;
    std::wstring language_tag;
    DWORD seq{0};
};

[[nodiscard]] std::vector<UserProfileTipRecord> ReadUserProfileTipsForTag(std::wstring_view tag) {
    std::vector<UserProfileTipRecord> out;
    const std::wstring sub = std::wstring(kUserProfileSubKey) + L"\\" + std::wstring(tag);
    HKEY hlang = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, KEY_QUERY_VALUE, &hlang) != ERROR_SUCCESS) {
        return out;
    }
    for (DWORD idx = 0;; ++idx) {
        wchar_t val_name[260]{};
        DWORD val_cch = static_cast<DWORD>(std::size(val_name));
        DWORD type = 0;
        DWORD data = 0;
        DWORD cb = sizeof(data);
        const LSTATUS st = ::RegEnumValueW(
            hlang,
            idx,
            val_name,
            &val_cch,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(&data),
            &cb);
        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st != ERROR_SUCCESS || type != REG_DWORD || cb != sizeof(DWORD) || data == 0) {
            continue;
        }
        const std::wstring_view name_sv(val_name, val_cch);
        if (name_sv.find(L':') != std::wstring_view::npos) {
            out.push_back(UserProfileTipRecord{std::wstring(name_sv), std::wstring(tag), data});
        }
    }
    ::RegCloseKey(hlang);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.seq < b.seq;
    });
    return out;
}

void RewriteUserProfileTipsSequence(
    std::wstring_view tag,
    const std::vector<std::wstring>& ordered_tip_ids) {
    const std::wstring sub = std::wstring(kUserProfileSubKey) + L"\\" + std::wstring(tag);
    HKEY hlang = nullptr;
    DWORD disp = 0;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            sub.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr,
            &hlang,
            &disp) != ERROR_SUCCESS) {
        return;
    }

    // Collect existing tip value names to remove stale entries
    std::vector<std::wstring> existing_tip_names;
    for (DWORD idx = 0;; ++idx) {
        wchar_t val_name[260]{};
        DWORD val_cch = static_cast<DWORD>(std::size(val_name));
        DWORD type = 0;
        const LSTATUS st = ::RegEnumValueW(
            hlang, idx, val_name, &val_cch, nullptr, &type, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) break;
        if (st == ERROR_SUCCESS && type == REG_DWORD) {
            std::wstring_view sv(val_name, val_cch);
            if (sv.find(L':') != std::wstring_view::npos) {
                existing_tip_names.emplace_back(sv);
            }
        }
    }

    for (const auto& old_name : existing_tip_names) {
        bool keep = false;
        for (const auto& id : ordered_tip_ids) {
            if (EqualsIgnoreCaseAscii(old_name, id)) {
                keep = true;
                break;
            }
        }
        if (!keep) {
            (void)::RegDeleteValueW(hlang, old_name.c_str());
        }
    }

    DWORD seq = 1u;
    for (const auto& id : ordered_tip_ids) {
        (void)::RegSetValueExW(
            hlang,
            id.c_str(),
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&seq),
            sizeof(seq));
        ++seq;
    }
    ::RegCloseKey(hlang);
}

[[nodiscard]] std::unordered_map<std::wstring, std::wstring> BuildLocalizedNameMapForLangId(
    const ScopedInputDll& dll,
    uint16_t lang_id) {
    std::unordered_map<std::wstring, std::wstring> map;
    if (dll.enum_setup == nullptr || lang_id == 0) {
        return map;
    }
    const UINT count = dll.enum_setup(lang_id, nullptr, 0, 0);
    if (count == 0 || count > 1024u) {
        return map;
    }
    std::vector<LayoutOrTipNative> items(count);
    const UINT got = (std::min)(dll.enum_setup(lang_id, items.data(), count, 0), count);
    for (UINT i = 0; i < got; ++i) {
        items[i].szId[MAX_PATH - 1] = L'\0';
        items[i].szName[MAX_PATH - 1] = L'\0';
        if (items[i].szId[0] != L'\0' && items[i].szName[0] != L'\0') {
            map[ToUpperAscii(items[i].szId)] = items[i].szName;
        }
    }
    return map;
}

[[nodiscard]] bool IsChsPinyinId(std::wstring_view id) noexcept {
    return ContainsIgnoreCaseAscii(id, kChsPinyinTipClsid) &&
           ContainsIgnoreCaseAscii(id, kChsPinyinProfileGuid);
}

[[nodiscard]] bool IsChsWubiId(std::wstring_view id) noexcept {
    return ContainsIgnoreCaseAscii(id, kChsWubiTipClsid) &&
           ContainsIgnoreCaseAscii(id, kChsWubiProfileGuid);
}

void NotifyChsImeConfigChanged() noexcept {
    HMODULE hmsctf = ::LoadLibraryExW(L"msctf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hmsctf != nullptr) {
        using FnTfPostAllThreadMsg = HRESULT(WINAPI*)(DWORD, DWORD);
        const auto fn_post = reinterpret_cast<FnTfPostAllThreadMsg>(
            ::GetProcAddress(hmsctf, "TF_PostAllThreadMsg"));
        if (fn_post != nullptr) {
            (void)fn_post(0x02u, 0u);
        }
        ::FreeLibrary(hmsctf);
    }
}

void BroadcastIntlSettingChange() noexcept {
    DWORD_PTR res = 0;
    (void)::SendMessageTimeoutW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"intl"),
        SMTO_ABORTIFHUNG | SMTO_NORMAL,
        150,
        &res);
}

[[nodiscard]] bool IsLegacyChineseImmHklLocal(HKL hkl) noexcept {
    if (hkl == nullptr) {
        return false;
    }
    const ULONG_PTR raw = reinterpret_cast<ULONG_PTR>(hkl);
    const LANGID lang_id = LOWORD(raw);
    const WORD device_id = HIWORD(raw);
    return PRIMARYLANGID(lang_id) == LANG_CHINESE &&
           (device_id & 0xF000u) == 0xE000u;
}

[[nodiscard]] bool IsChineseImeHklLocal(HKL hkl) noexcept {
    if (hkl == nullptr) {
        return false;
    }
    const LANGID lang_id = LOWORD(reinterpret_cast<ULONG_PTR>(hkl));
    const WORD primary_lang = PRIMARYLANGID(lang_id);
    if (primary_lang != LANG_CHINESE) {
        return false;
    }
    const WORD device_id = HIWORD(reinterpret_cast<ULONG_PTR>(hkl));
    if (device_id == 0x0409u) {
        return false;
    }
    return true;
}

[[nodiscard]] bool ParseTipGuids(
    std::wstring_view tip_id,
    uint16_t& out_lang_id,
    CLSID& out_clsid,
    GUID& out_profile_guid) noexcept {
    if (!ParseTipLangId(tip_id, out_lang_id)) {
        return false;
    }
    const size_t first_open = tip_id.find(L'{');
    if (first_open == std::wstring_view::npos) return false;
    const size_t first_close = tip_id.find(L'}', first_open);
    if (first_close == std::wstring_view::npos) return false;
    const size_t second_open = tip_id.find(L'{', first_close + 1);
    if (second_open == std::wstring_view::npos) return false;
    const size_t second_close = tip_id.find(L'}', second_open);
    if (second_close == std::wstring_view::npos) return false;

    const std::wstring clsid_str(tip_id.substr(first_open, first_close - first_open + 1));
    const std::wstring prof_str(tip_id.substr(second_open, second_close - second_open + 1));
    return SUCCEEDED(::CLSIDFromString(clsid_str.c_str(), &out_clsid)) &&
           SUCCEEDED(::CLSIDFromString(prof_str.c_str(), &out_profile_guid));
}

[[nodiscard]] bool ParseKlidHex(std::wstring_view tip_id, std::wstring& out_klid) {
    const size_t colon = tip_id.find(L':');
    if (colon == std::wstring_view::npos || colon + 1 >= tip_id.size()) {
        return false;
    }
    const std::wstring_view tail = tip_id.substr(colon + 1);
    if (tail.size() != 8 || tail.find(L'{') != std::wstring_view::npos) {
        return false;
    }
    for (wchar_t ch : tail) {
        if (!std::iswxdigit(ch)) {
            return false;
        }
    }
    out_klid.assign(tail);
    return true;
}

[[nodiscard]] std::wstring FormatTipProfileId(
    uint16_t lang_id,
    const CLSID& clsid,
    const GUID& guid_profile) {
    wchar_t clsid_buf[64]{};
    wchar_t prof_buf[64]{};
    if (::StringFromGUID2(clsid, clsid_buf, static_cast<int>(std::size(clsid_buf))) <= 0 ||
        ::StringFromGUID2(guid_profile, prof_buf, static_cast<int>(std::size(prof_buf))) <= 0) {
        return {};
    }
    wchar_t prefix[16]{};
    std::swprintf(prefix, std::size(prefix), L"%04X:", lang_id);
    std::wstring out(prefix);
    out += clsid_buf;
    out += prof_buf;
    return out;
}

class ScopedTsfThreadActivation final {
public:
    ScopedTsfThreadActivation() noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            need_com_uninit_ = true;
        } else if (hr != RPC_E_CHANGED_MODE) {
            return;
        }
        if (SUCCEEDED(::CoCreateInstance(
                CLSID_TF_ThreadMgr,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&thread_mgr_))) &&
            thread_mgr_) {
            TfClientId cid = TF_CLIENTID_NULL;
            if (SUCCEEDED(thread_mgr_->Activate(&cid))) {
                activated_ = true;
            }
        }
    }

    ~ScopedTsfThreadActivation() noexcept {
        if (activated_ && thread_mgr_) {
            (void)thread_mgr_->Deactivate();
        }
        thread_mgr_.Reset();
        if (need_com_uninit_) {
            ::CoUninitialize();
        }
    }

    ScopedTsfThreadActivation(const ScopedTsfThreadActivation&) = delete;
    ScopedTsfThreadActivation& operator=(const ScopedTsfThreadActivation&) = delete;

private:
    Microsoft::WRL::ComPtr<ITfThreadMgr> thread_mgr_;
    bool activated_ = false;
    bool need_com_uninit_ = false;
};

[[nodiscard]] bool QueryActiveTsfKeyboardProfile(
    TF_INPUTPROCESSORPROFILE& out_prof,
    LANGID check_chinese_tip_lang,
    bool& out_tsf_enum_valid,
    bool& out_has_enabled_chinese_tip_for_lang) noexcept {
    out_prof = {};
    out_tsf_enum_valid = false;
    out_has_enabled_chinese_tip_for_lang = false;
    ScopedTsfThreadActivation tsf_guard;
    Microsoft::WRL::ComPtr<ITfInputProcessorProfileMgr> mgr;
    if (FAILED(::CoCreateInstance(
            CLSID_TF_InputProcessorProfiles,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&mgr))) ||
        !mgr) {
        return false;
    }

    Microsoft::WRL::ComPtr<IEnumTfInputProcessorProfiles> enumerator;
    if (SUCCEEDED(mgr->EnumProfiles(0, &enumerator)) && enumerator) {
        TF_INPUTPROCESSORPROFILE prof{};
        ULONG fetched = 0;
        while (enumerator->Next(1, &prof, &fetched) == S_OK && fetched == 1) {
            if ((prof.dwFlags & TF_IPP_FLAG_ENABLED) == 0u ||
                (prof.dwFlags & TF_IPP_FLAG_SUBSTITUTEDBYINPUTPROCESSOR) != 0u) {
                continue;
            }
            if (prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR &&
                ::IsEqualGUID(prof.catid, GUID_TFCAT_TIP_KEYBOARD) &&
                PRIMARYLANGID(prof.langid) == LANG_CHINESE &&
                check_chinese_tip_lang != 0u &&
                prof.langid == check_chinese_tip_lang) {
                out_has_enabled_chinese_tip_for_lang = true;
            }
        }
        out_tsf_enum_valid = true;
    }

    return SUCCEEDED(mgr->GetActiveProfile(GUID_TFCAT_TIP_KEYBOARD, &out_prof));
}

void EnableTsfLanguageProfileIfTip(std::wstring_view tip_id) noexcept {
    uint16_t lang_id = 0;
    CLSID clsid{};
    GUID guid_profile{};
    if (!ParseTipGuids(tip_id, lang_id, clsid, guid_profile)) {
        return;
    }
    ScopedTsfThreadActivation tsf_guard;
    Microsoft::WRL::ComPtr<ITfInputProcessorProfiles> profiles;
    if (SUCCEEDED(::CoCreateInstance(
            CLSID_TF_InputProcessorProfiles,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&profiles))) &&
        profiles) {
        (void)profiles->EnableLanguageProfile(clsid, lang_id, guid_profile, TRUE);
    }
}

[[nodiscard]] HWND ResolveFocusWindow(HWND target_hwnd, DWORD& out_tid) noexcept {
    out_tid = 0;
    if (target_hwnd == nullptr || !::IsWindow(target_hwnd)) {
        target_hwnd = ::GetForegroundWindow();
    }
    if (target_hwnd == nullptr || !::IsWindow(target_hwnd)) {
        return nullptr;
    }
    DWORD fg_tid = ::GetWindowThreadProcessId(target_hwnd, nullptr);
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (fg_tid != 0 && ::GetGUIThreadInfo(fg_tid, &gti) != FALSE &&
        gti.hwndFocus != nullptr && ::IsWindow(gti.hwndFocus)) {
        out_tid = ::GetWindowThreadProcessId(gti.hwndFocus, nullptr);
        return gti.hwndFocus;
    }
    out_tid = fg_tid;
    return target_hwnd;
}

[[nodiscard]] bool IsTipStillEnabledLive(const ScopedInputDll& dll, std::wstring_view tip_id) {
    if (dll.enum_enabled == nullptr) {
        return false;
    }
    const UINT cnt = dll.enum_enabled(nullptr, nullptr, nullptr, nullptr, 0);
    if (cnt == 0 || cnt > 256u) {
        return false;
    }
    std::vector<LayoutOrTipProfileNative> raw(cnt);
    const UINT got = (std::min)(dll.enum_enabled(nullptr, nullptr, nullptr, raw.data(), cnt), cnt);
    for (UINT i = 0; i < got; ++i) {
        raw[i].szId[MAX_PATH - 1] = L'\0';
        if ((raw[i].dwFlags & kLotDisabled) != 0u || raw[i].szId[0] == L'\0') {
            continue;
        }
        if (EqualsIgnoreCaseAscii(raw[i].szId, tip_id)) {
            return true;
        }
    }
    return false;
}

} // namespace

InputSettingsSnapshot QueryInputSettingsSnapshot() {
    InputSettingsSnapshot snap{};

    ScopedInputDll dll;

    // 1. Collect live default & active profile metadata from input.dll
    std::wstring live_default_id_upper;
    std::vector<LayoutOrTipProfileNative> live_enabled;
    if (dll.enum_enabled != nullptr) {
        const UINT cnt = dll.enum_enabled(nullptr, nullptr, nullptr, nullptr, 0);
        if (cnt > 0 && cnt <= 256u) {
            std::vector<LayoutOrTipProfileNative> raw(cnt);
            const UINT got = (std::min)(dll.enum_enabled(nullptr, nullptr, nullptr, raw.data(), cnt), cnt);
            for (UINT i = 0; i < got; ++i) {
                raw[i].szId[MAX_PATH - 1] = L'\0';
                if ((raw[i].dwFlags & kLotDisabled) != 0u || raw[i].szId[0] == L'\0') {
                    continue;
                }
                if ((raw[i].dwFlags & kLotDefault) != 0u && live_default_id_upper.empty()) {
                    live_default_id_upper = ToUpperAscii(raw[i].szId);
                }
                live_enabled.push_back(raw[i]);
            }
        }
    }

    // 2. Build authoritative ordered list from HKCU\Control Panel\International\User Profile
    std::unordered_map<uint16_t, std::unordered_map<std::wstring, std::wstring>> name_cache;
    auto resolve_tip_name = [&](uint16_t lang_id, std::wstring_view tip_id) -> std::wstring {
        auto it = name_cache.find(lang_id);
        if (it == name_cache.end()) {
            it = name_cache.emplace(lang_id, BuildLocalizedNameMapForLangId(dll, lang_id)).first;
        }
        const std::wstring key = ToUpperAscii(tip_id);
        if (auto found = it->second.find(key); found != it->second.end()) {
            return found->second;
        }
        // Fallback: match by KLID/GUID suffix ignoring leading langid prefix
        const size_t colon = key.find(L':');
        if (colon != std::wstring::npos) {
            const std::wstring_view suffix = std::wstring_view(key).substr(colon);
            for (const auto& [k, v] : it->second) {
                if (k.size() >= suffix.size() &&
                    std::wstring_view(k).substr(k.size() - suffix.size()) == suffix) {
                    return v;
                }
            }
        }
        return std::wstring(tip_id);
    };

    std::unordered_set<std::wstring> seen_ids;
    const auto user_tags = ReadUserProfileLanguageTags();
    for (const auto& tag : user_tags) {
        const auto tips = ReadUserProfileTipsForTag(tag);
        for (const auto& rec : tips) {
            const std::wstring upper_id = ToUpperAscii(rec.id);
            if (!seen_ids.insert(upper_id).second) {
                continue;
            }
            uint16_t lang_id = 0;
            if (!ParseTipLangId(rec.id, lang_id)) {
                lang_id = LangIdForLanguageTag(tag);
            }
            InputProfileEntry entry{};
            entry.id = rec.id;
            entry.lang_id = lang_id;
            entry.language_tag = tag;
            entry.language_name = ResolveLocalizedLanguageName(tag, lang_id);
            entry.display_name = resolve_tip_name(lang_id, rec.id);
            entry.is_ime = (rec.id.find(L'{') != std::wstring::npos);
            entry.is_default = (!live_default_id_upper.empty() && upper_id == live_default_id_upper);
            snap.enabled_profiles.push_back(std::move(entry));
        }
    }

    // Merge any live enabled profiles from input.dll that are not explicitly listed under User Profile
    for (const auto& raw : live_enabled) {
        const std::wstring id(raw.szId);
        const std::wstring upper_id = ToUpperAscii(id);
        if (!seen_ids.insert(upper_id).second) {
            continue;
        }
        const std::wstring tag = DefaultLanguageTagForLangId(raw.langid);
        InputProfileEntry entry{};
        entry.id = id;
        entry.lang_id = raw.langid;
        entry.language_tag = tag;
        entry.language_name = ResolveLocalizedLanguageName(tag, raw.langid);
        entry.display_name = resolve_tip_name(raw.langid, id);
        entry.is_ime = (id.find(L'{') != std::wstring::npos);
        entry.is_default = ((raw.dwFlags & kLotDefault) != 0u);
        snap.enabled_profiles.push_back(std::move(entry));
    }

    if (!snap.enabled_profiles.empty()) {
        bool any_default = false;
        for (const auto& p : snap.enabled_profiles) {
            if (p.is_default) {
                any_default = true;
                break;
            }
        }
        if (!any_default) {
            snap.enabled_profiles.front().is_default = true;
        }
    }

    // 3. Advanced system keyboard options
    (void)ReadRegString(HKEY_CURRENT_USER, kUserProfileSubKey, L"InputMethodOverride", snap.default_override_id);

    BOOL per_app = FALSE;
    if (::SystemParametersInfoW(SPI_GETTHREADLOCALINPUTSETTINGS, 0, &per_app, 0) != FALSE) {
        snap.per_app_input_method = (per_app != FALSE);
    }

    // 4. Microsoft CHS IME (Pinyin / Wubi) detection & settings
    for (const auto& p : snap.enabled_profiles) {
        if (IsChsPinyinId(p.id)) snap.chs_ime.pinyin_enabled = true;
        if (IsChsWubiId(p.id)) snap.chs_ime.wubi_enabled = true;
    }

    if (snap.chs_ime.pinyin_enabled || snap.chs_ime.wubi_enabled) {
        auto read_bool = [](const wchar_t* name, bool def_val) noexcept -> bool {
            DWORD v = 0;
            return ReadRegDword(HKEY_CURRENT_USER, kChsSettingsSubKey, name, v) ? (v != 0u) : def_val;
        };
        auto read_u32 = [](const wchar_t* subkey, const wchar_t* name, uint32_t def_val) noexcept -> uint32_t {
            DWORD v = 0;
            return ReadRegDword(HKEY_CURRENT_USER, subkey, name, v) ? static_cast<uint32_t>(v) : def_val;
        };
        auto parse_switch_key = [](uint32_t raw) noexcept -> ChsEnglishSwitchKey {
            if (raw == 1u) return ChsEnglishSwitchKey::Ctrl;
            if (raw == 2u) return ChsEnglishSwitchKey::None;
            return ChsEnglishSwitchKey::Shift;
        };

        snap.chs_ime.default_english_mode = read_bool(L"Default Mode", false);
        snap.chs_ime.english_switch_key =
            parse_switch_key(read_u32(kChsSettingsSubKey, L"English Switch Key", 0u));
        snap.chs_ime.half_width_by_default = read_bool(L"HalfWidthInputModeByDefault", true);
        snap.chs_ime.full_half_width_switch_key = read_bool(L"EnableFullHalfWidthSwitchKey", false);
        snap.chs_ime.english_punctuation_in_chinese =
            read_bool(L"UseEnglishPunctuationsInChineseInputMode", false);
        snap.chs_ime.punctuation_switch_key =
            read_bool(L"EnableChineseEnglishPunctuationSwitch", true);
        snap.chs_ime.traditional_output = read_bool(L"Output CharSet", false);
        snap.chs_ime.simp_trad_switch_key =
            read_bool(L"EnableSimplifiedTraditionalOutputSwitch", true);
        snap.chs_ime.double_pinyin_enabled = read_bool(L"Enable Double Pinyin", false);
        snap.chs_ime.double_pinyin_scheme = read_u32(kChsSettingsSubKey, L"DoublePinyinScheme", 0u);
        snap.chs_ime.fuzzy_pinyin_enabled = read_bool(L"Enable Fuzzy Input", false);
        snap.chs_ime.cloud_candidate_enabled = read_bool(L"Enable Cloud Candidate", true);
        snap.chs_ime.dynamic_ranking_enabled = read_bool(L"Enable Dynamic Candidate Ranking", true);
        snap.chs_ime.self_learning_enabled = read_bool(L"Enable Self-learning", true);
        snap.chs_ime.auto_correction_enabled = read_bool(L"Enable Auto Correction", true);
        snap.chs_ime.pinyin_max_candidates = std::clamp(
            read_u32(kChsPinyinCandSubKey, L"MaxCandidates", 5u), 3u, 9u);

        snap.chs_ime.wubi_english_switch_key =
            parse_switch_key(read_u32(kChsSettingsSubKey, L"Wubi English Switch Key", 0u));
        snap.chs_ime.wubi_pinyin_mix = read_bool(L"PinyinMixEnable", false);
        snap.chs_ime.wubi_single_char_only = read_bool(L"Wubi Single Char Candidate", false);
        snap.chs_ime.wubi_beep_enabled = read_bool(L"Wubi Beep Enable", true);
        snap.chs_ime.wubi_max_candidates = std::clamp(
            read_u32(kChsWubiCandSubKey, L"MaxCandidates", 5u), 3u, 9u);
    }

    return snap;
}

std::vector<InputLanguageCatalogGroup> QueryAvailableInputCatalog() {
    std::vector<InputLanguageCatalogGroup> groups;
    ScopedInputDll dll;
    if (dll.enum_setup == nullptr) {
        return groups;
    }

    struct LangSpec {
        uint16_t lang_id;
        std::wstring tag;
        std::vector<std::wstring> preferred_klids;
    };

    // Curated common languages + any language already present in the user's profile
    std::vector<LangSpec> specs = {
        {0x0804, L"zh-Hans-CN", {L"0804:00000804"}},
        {0x0409, L"en-US",      {L"0409:00000409", L"0409:00020409", L"0409:00010409"}},
        {0x0404, L"zh-Hant-TW", {L"0404:00000404"}},
        {0x0411, L"ja",         {L"0411:00000411"}},
        {0x0412, L"ko",         {L"0412:00000412"}},
        {0x0809, L"en-GB",      {L"0809:00000809"}},
        {0x0407, L"de-DE",      {L"0407:00000407"}},
        {0x040C, L"fr-FR",      {L"040C:0000040C"}},
        {0x0C0A, L"es-ES",      {L"0C0A:0000040A"}},
        {0x0419, L"ru-RU",      {L"0419:00000419"}},
    };

    const auto existing_tags = ReadUserProfileLanguageTags();
    for (const auto& tag : existing_tags) {
        const uint16_t lid = LangIdForLanguageTag(tag);
        if (lid == 0) continue;
        const bool already = std::any_of(specs.begin(), specs.end(), [&](const LangSpec& s) {
            return s.lang_id == lid;
        });
        if (!already) {
            wchar_t default_klid[32]{};
            std::swprintf(default_klid, std::size(default_klid), L"%04x:0000%04x", lid, lid);
            specs.push_back(LangSpec{lid, tag, {default_klid, L"00000409"}});
        }
    }

    for (const auto& spec : specs) {
        const UINT count = dll.enum_setup(spec.lang_id, nullptr, 0, 0);
        if (count == 0 || count > 1024u) {
            continue;
        }
        std::vector<LayoutOrTipNative> raw(count);
        const UINT got = (std::min)(dll.enum_setup(spec.lang_id, raw.data(), count, 0), count);
        if (got == 0) {
            continue;
        }

        InputLanguageCatalogGroup grp{};
        grp.lang_id = spec.lang_id;
        grp.language_tag = spec.tag;
        grp.language_name = ResolveLocalizedLanguageName(spec.tag, spec.lang_id);

        std::unordered_set<std::wstring> added_ids;

        // First add all TIPs (IMEs — built-in & 3rd-party) registered for this language
        for (UINT i = 0; i < got; ++i) {
            raw[i].szId[MAX_PATH - 1] = L'\0';
            raw[i].szName[MAX_PATH - 1] = L'\0';
            const std::wstring_view id_sv(raw[i].szId);
            if (id_sv.empty() || id_sv.find(L'{') == std::wstring_view::npos) {
                continue;
            }
            if (!added_ids.insert(ToUpperAscii(id_sv)).second) {
                continue;
            }
            InputProfileEntry entry{};
            entry.id = std::wstring(id_sv);
            entry.display_name = raw[i].szName[0] != L'\0' ? std::wstring(raw[i].szName) : entry.id;
            entry.language_tag = spec.tag;
            entry.language_name = grp.language_name;
            entry.lang_id = spec.lang_id;
            entry.is_ime = true;
            grp.profiles.push_back(std::move(entry));
        }

        // Next add preferred native keyboard layouts for this language (keeps menu clean, avoids 217 unrelated foreign layouts)
        for (const auto& pref : spec.preferred_klids) {
            for (UINT i = 0; i < got; ++i) {
                const std::wstring_view id_sv(raw[i].szId);
                if (id_sv.empty() || id_sv.find(L'{') != std::wstring_view::npos) {
                    continue;
                }
                if (EqualsIgnoreCaseAscii(id_sv, pref) ||
                    (pref.size() == 8 && id_sv.size() >= 8 &&
                     EqualsIgnoreCaseAscii(id_sv.substr(id_sv.size() - 8), pref))) {
                    if (!added_ids.insert(ToUpperAscii(id_sv)).second) {
                        break;
                    }
                    InputProfileEntry entry{};
                    entry.id = std::wstring(id_sv);
                    entry.display_name = raw[i].szName[0] != L'\0' ? std::wstring(raw[i].szName) : entry.id;
                    entry.language_tag = spec.tag;
                    entry.language_name = grp.language_name;
                    entry.lang_id = spec.lang_id;
                    entry.is_ime = false;
                    grp.profiles.push_back(std::move(entry));
                    break;
                }
            }
        }

        if (!grp.profiles.empty()) {
            groups.push_back(std::move(grp));
        }
    }

    return groups;
}

bool AddInputProfile(std::wstring_view tip_id, std::wstring_view language_tag) {
    if (tip_id.empty()) {
        return false;
    }
    ScopedInputDll dll;
    if (dll.install_tip == nullptr) {
        return false;
    }

    const std::wstring tip_str(tip_id);
    if (dll.install_tip(tip_str.c_str(), 0u) == FALSE) {
        return false;
    }
    EnableTsfLanguageProfileIfTip(tip_id);

    uint16_t lang_id = 0;
    (void)ParseTipLangId(tip_id, lang_id);
    std::wstring resolved_tag = !language_tag.empty()
        ? std::wstring(language_tag)
        : DefaultLanguageTagForLangId(lang_id);

    // Sync HKCU\Control Panel\International\User Profile
    auto tags = ReadUserProfileLanguageTags();
    bool has_tag = false;
    for (const auto& t : tags) {
        if (EqualsIgnoreCaseAscii(t, resolved_tag) ||
            (lang_id != 0 && LangIdForLanguageTag(t) == lang_id)) {
            resolved_tag = t;
            has_tag = true;
            break;
        }
    }
    if (!has_tag) {
        tags.push_back(resolved_tag);
        (void)WriteUserProfileLanguageTags(tags);
    }

    auto existing_tips = ReadUserProfileTipsForTag(resolved_tag);
    std::vector<std::wstring> ordered;
    bool already_in_list = false;
    for (const auto& rec : existing_tips) {
        ordered.push_back(rec.id);
        if (EqualsIgnoreCaseAscii(rec.id, tip_str)) {
            already_in_list = true;
        }
    }
    if (!already_in_list) {
        ordered.push_back(tip_str);
    }
    RewriteUserProfileTipsSequence(resolved_tag, ordered);

    // If user enabled Microsoft Pinyin or Wubi under Explorer-less LiteShell, ensure legacy fallback applies
    if (IsChsPinyinId(tip_id) || IsChsWubiId(tip_id)) {
        (void)ime_compat::ApplyLegacyImeFallbackAtRoot(HKEY_CURRENT_USER, true);
    }

    BroadcastIntlSettingChange();
    return true;
}

bool RemoveInputProfile(std::wstring_view tip_id) {
    if (tip_id.empty()) {
        return false;
    }

    // Protect: never allow removing the last remaining input profile
    const auto snap = QueryInputSettingsSnapshot();
    if (snap.enabled_profiles.size() <= 1u) {
        return false;
    }

    ScopedInputDll dll;
    if (dll.install_tip == nullptr) {
        return false;
    }

    // If removing the current default profile, promote another remaining profile first
    bool removing_default = false;
    std::wstring fallback_default_id;
    for (const auto& p : snap.enabled_profiles) {
        if (EqualsIgnoreCaseAscii(p.id, tip_id)) {
            removing_default = p.is_default;
        } else if (fallback_default_id.empty()) {
            fallback_default_id = p.id;
        }
    }
    if (removing_default && !fallback_default_id.empty()) {
        (void)SetDefaultInputProfile(fallback_default_id);
    }

    const std::wstring tip_str(tip_id);
    const BOOL uninstalled = dll.install_tip(tip_str.c_str(), kIlotUninstall);
    if (uninstalled == FALSE && IsTipStillEnabledLive(dll, tip_str)) {
        return false;
    }

    // Sync HKCU\Control Panel\International\User Profile
    auto tags = ReadUserProfileLanguageTags();
    std::vector<std::wstring> kept_tags;
    for (const auto& tag : tags) {
        const auto tips = ReadUserProfileTipsForTag(tag);
        std::vector<std::wstring> remaining;
        bool removed_here = false;
        for (const auto& rec : tips) {
            if (EqualsIgnoreCaseAscii(rec.id, tip_str)) {
                removed_here = true;
                continue;
            }
            remaining.push_back(rec.id);
        }
        if (removed_here) {
            if (remaining.empty()) {
                const std::wstring sub = std::wstring(kUserProfileSubKey) + L"\\" + tag;
                (void)::RegDeleteTreeW(HKEY_CURRENT_USER, sub.c_str());
                continue; // Drop language tag once no keyboards/IMEs remain under it
            }
            RewriteUserProfileTipsSequence(tag, remaining);
        }
        kept_tags.push_back(tag);
    }
    if (kept_tags.size() != tags.size()) {
        (void)WriteUserProfileLanguageTags(kept_tags);
    }

    // Clear InputMethodOverride if it pointed to the removed profile
    if (!snap.default_override_id.empty() &&
        EqualsIgnoreCaseAscii(snap.default_override_id, tip_id)) {
        (void)SetInputMethodOverride(L"");
    }

    BroadcastIntlSettingChange();
    return true;
}

bool SetDefaultInputProfile(std::wstring_view tip_id) {
    if (tip_id.empty()) {
        return false;
    }
    ScopedInputDll dll;
    if (dll.set_default == nullptr) {
        return false;
    }

    const std::wstring tip_str(tip_id);
    if (dll.set_default(tip_str.c_str(), 0u) == FALSE) {
        return false;
    }

    // Reorder User Profile so this language & profile sit first
    auto tags = ReadUserProfileLanguageTags();
    std::wstring matched_tag;
    for (const auto& tag : tags) {
        const auto tips = ReadUserProfileTipsForTag(tag);
        for (const auto& rec : tips) {
            if (EqualsIgnoreCaseAscii(rec.id, tip_str)) {
                matched_tag = tag;
                std::vector<std::wstring> reordered;
                reordered.push_back(rec.id);
                for (const auto& other : tips) {
                    if (!EqualsIgnoreCaseAscii(other.id, tip_str)) {
                        reordered.push_back(other.id);
                    }
                }
                RewriteUserProfileTipsSequence(tag, reordered);
                break;
            }
        }
        if (!matched_tag.empty()) {
            break;
        }
    }

    if (!matched_tag.empty()) {
        std::vector<std::wstring> reordered_tags;
        reordered_tags.push_back(matched_tag);
        for (const auto& tag : tags) {
            if (!EqualsIgnoreCaseAscii(tag, matched_tag)) {
                reordered_tags.push_back(tag);
            }
        }
        (void)WriteUserProfileLanguageTags(reordered_tags);
    }

    // Clear a stale InputMethodOverride pointing elsewhere so the new default takes effect cleanly
    std::wstring cur_override;
    if (ReadRegString(HKEY_CURRENT_USER, kUserProfileSubKey, L"InputMethodOverride", cur_override) &&
        !cur_override.empty() &&
        !EqualsIgnoreCaseAscii(cur_override, tip_str)) {
        HKEY hup = nullptr;
        if (::RegOpenKeyExW(HKEY_CURRENT_USER, kUserProfileSubKey, 0, KEY_SET_VALUE, &hup) == ERROR_SUCCESS) {
            (void)::RegDeleteValueW(hup, L"InputMethodOverride");
            ::RegCloseKey(hup);
        }
    }

    BroadcastIntlSettingChange();
    return true;
}

bool SetInputMethodOverride(std::wstring_view tip_id) {
    HKEY hup = nullptr;
    DWORD disp = 0;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kUserProfileSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hup,
            &disp) != ERROR_SUCCESS) {
        return false;
    }

    bool ok = false;
    if (tip_id.empty()) {
        const LSTATUS st = ::RegDeleteValueW(hup, L"InputMethodOverride");
        ok = (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND);
        if (ok) {
            // Restore live session default back to the top profile in User Profile
            const auto tags = ReadUserProfileLanguageTags();
            for (const auto& tag : tags) {
                const auto tips = ReadUserProfileTipsForTag(tag);
                if (!tips.empty()) {
                    ScopedInputDll dll;
                    if (dll.set_default != nullptr) {
                        (void)dll.set_default(tips.front().id.c_str(), 0u);
                    }
                    break;
                }
            }
        }
    } else {
        const std::wstring val(tip_id);
        const DWORD cb = static_cast<DWORD>((val.size() + 1u) * sizeof(wchar_t));
        ok = (::RegSetValueExW(
                  hup,
                  L"InputMethodOverride",
                  0,
                  REG_SZ,
                  reinterpret_cast<const BYTE*>(val.c_str()),
                  cb) == ERROR_SUCCESS);
        if (ok) {
            ScopedInputDll dll;
            if (dll.set_default != nullptr) {
                (void)dll.set_default(val.c_str(), 0u);
            }
        }
    }
    ::RegCloseKey(hup);

    if (ok) {
        BroadcastIntlSettingChange();
    }
    return ok;
}

bool SetPerAppInputMethod(bool enabled) {
    return ::SystemParametersInfoW(
               SPI_SETTHREADLOCALINPUTSETTINGS,
               0,
               reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(enabled ? 1u : 0u)),
               SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetChsImeDwordSetting(std::wstring_view value_name, uint32_t value) {
    if (value_name.empty()) {
        return false;
    }
    HKEY hkey = nullptr;
    DWORD disp = 0;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kChsSettingsSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hkey,
            &disp) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD dw = static_cast<DWORD>(value);
    const std::wstring name(value_name);
    const LSTATUS st = ::RegSetValueExW(
        hkey,
        name.c_str(),
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&dw),
        sizeof(dw));
    ::RegCloseKey(hkey);
    if (st != ERROR_SUCCESS) {
        return false;
    }
    // ChsIME.exe watches HKCU\Software\Microsoft\InputMethod\Settings\CHS via RegNotifyChangeKeyValue;
    // also nudge TSF threads so active contexts refresh promptly.
    NotifyChsImeConfigChanged();
    return true;
}

bool SetChsCandidateWindowMaxCandidates(bool is_wubi, uint32_t max_candidates) {
    const uint32_t clamped = std::clamp(max_candidates, 3u, 9u);
    const wchar_t* subkey = is_wubi ? kChsWubiCandSubKey : kChsPinyinCandSubKey;
    HKEY hkey = nullptr;
    DWORD disp = 0;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            subkey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hkey,
            &disp) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD dw = static_cast<DWORD>(clamped);
    const LSTATUS st = ::RegSetValueExW(
        hkey,
        L"MaxCandidates",
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&dw),
        sizeof(dw));
    ::RegCloseKey(hkey);
    if (st != ERROR_SUCCESS) {
        return false;
    }
    // Ensure fixed candidate count mode is enabled so Windows 11 honors MaxCandidates
    (void)SetChsImeDwordSetting(L"EnableFixedCandidateCountMode", 1u);
    return true;
}

void LaunchAdvancedKeySettings() {
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = L"shell32.dll,Control_RunDLL input.dll,,{C07337D3-DB2C-4D0B-9A93-B722A6C106E2}";
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchKeyboardProperties() {
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = L"shell32.dll,Control_RunDLL main.cpl,@1";
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchRegionSettings() {
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = L"shell32.dll,Control_RunDLL intl.cpl";
    ProcessLauncher::LaunchAsync(std::move(req));
}

ForegroundImeStatus QueryForegroundImeStatus(HWND target_hwnd) noexcept {
    ForegroundImeStatus status{};
    DWORD fg_tid = 0;
    status.target_hwnd = ResolveFocusWindow(target_hwnd, fg_tid);
    if (status.target_hwnd == nullptr) {
        return status;
    }

    HKL hkl = ::GetKeyboardLayout(fg_tid);
    if (hkl == nullptr && fg_tid != 0) {
        hkl = ::GetKeyboardLayout(0);
    }
    status.current_hkl = hkl;

    const LANGID hkl_lang = (hkl != nullptr) ? LOWORD(reinterpret_cast<ULONG_PTR>(hkl)) : 0u;
    TF_INPUTPROCESSORPROFILE tsf_prof{};
    bool tsf_enum_valid = false;
    bool has_enabled_chinese_tip = false;
    const bool got_tsf = QueryActiveTsfKeyboardProfile(
        tsf_prof, hkl_lang, tsf_enum_valid, has_enabled_chinese_tip);

    if (IsLegacyChineseImmHklLocal(hkl)) {
        status.is_chinese_ime = true;
    } else if (got_tsf && (hkl_lang == 0u || tsf_prof.langid == hkl_lang)) {
        if (tsf_prof.dwProfileType == TF_PROFILETYPE_INPUTPROCESSOR) {
            status.has_active_tip = true;
            status.active_profile_id = FormatTipProfileId(
                tsf_prof.langid, tsf_prof.clsid, tsf_prof.guidProfile);
            status.is_chinese_ime = (PRIMARYLANGID(tsf_prof.langid) == LANG_CHINESE);
        } else if (tsf_prof.dwProfileType == TF_PROFILETYPE_KEYBOARDLAYOUT) {
            status.has_active_tip = false;
            status.is_chinese_ime = false;
        } else {
            status.is_chinese_ime = IsChineseImeHklLocal(hkl) &&
                (!tsf_enum_valid || has_enabled_chinese_tip);
        }
    } else {
        status.is_chinese_ime = IsChineseImeHklLocal(hkl) &&
            (!tsf_enum_valid || has_enabled_chinese_tip);
    }

    if (!status.is_chinese_ime) {
        return status;
    }

    const HWND ime_hwnd = ::ImmGetDefaultIMEWnd(status.target_hwnd);
    status.ime_hwnd = ime_hwnd;
    if (ime_hwnd == nullptr || !::IsWindow(ime_hwnd) || ::IsHungAppWindow(ime_hwnd)) {
        return status;
    }

    DWORD_PTR open_status = 0;
    DWORD_PTR conv_mode = 0;
    const LRESULT ok_open = ::SendMessageTimeoutW(
        ime_hwnd, WM_IME_CONTROL, kImcGetOpenStatus, 0,
        SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &open_status);
    const LRESULT ok_conv = ::SendMessageTimeoutW(
        ime_hwnd, WM_IME_CONTROL, kImcGetConversionMode, 0,
        SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &conv_mode);
    if (ok_open != 0 && ok_conv != 0) {
        status.is_chinese_mode = (open_status != 0) && ((conv_mode & IME_CMODE_NATIVE) != 0);
        status.is_full_width = ((conv_mode & IME_CMODE_FULLSHAPE) != 0);
        status.is_chinese_punctuation = ((conv_mode & IME_CMODE_SYMBOL) != 0);
    }
    return status;
}

namespace {

bool SetForegroundImeConversionBit(HWND target_hwnd, DWORD_PTR bit_mask, bool enable) noexcept {
    const auto status = QueryForegroundImeStatus(target_hwnd);
    if (!status.is_chinese_ime || status.ime_hwnd == nullptr ||
        !::IsWindow(status.ime_hwnd) || ::IsHungAppWindow(status.ime_hwnd)) {
        return false;
    }

    DWORD_PTR conv_mode = 0;
    if (::SendMessageTimeoutW(
            status.ime_hwnd, WM_IME_CONTROL, kImcGetConversionMode, 0,
            SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &conv_mode) == 0) {
        return false;
    }

    // Ensure IME is open when enabling full-width or Chinese punctuation
    if (enable) {
        DWORD_PTR dummy = 0;
        (void)::SendMessageTimeoutW(
            status.ime_hwnd, WM_IME_CONTROL, kImcSetOpenStatus, 1,
            SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &dummy);
        conv_mode |= bit_mask;
    } else {
        conv_mode &= ~bit_mask;
    }

    DWORD_PTR dummy = 0;
    return ::SendMessageTimeoutW(
               status.ime_hwnd, WM_IME_CONTROL, kImcSetConversionMode,
               static_cast<LPARAM>(conv_mode),
               SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &dummy) != 0;
}

} // namespace

bool SetForegroundImeChineseMode(HWND target_hwnd, bool chinese_mode) noexcept {
    const auto status = QueryForegroundImeStatus(target_hwnd);
    if (!status.is_chinese_ime || status.ime_hwnd == nullptr ||
        !::IsWindow(status.ime_hwnd) || ::IsHungAppWindow(status.ime_hwnd)) {
        return false;
    }

    DWORD_PTR dummy = 0;
    if (chinese_mode) {
        (void)::SendMessageTimeoutW(
            status.ime_hwnd, WM_IME_CONTROL, kImcSetOpenStatus, 1,
            SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &dummy);
        DWORD_PTR conv_mode = 0;
        if (::SendMessageTimeoutW(
                status.ime_hwnd, WM_IME_CONTROL, kImcGetConversionMode, 0,
                SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &conv_mode) != 0) {
            conv_mode |= IME_CMODE_NATIVE;
            (void)::SendMessageTimeoutW(
                status.ime_hwnd, WM_IME_CONTROL, kImcSetConversionMode,
                static_cast<LPARAM>(conv_mode),
                SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &dummy);
        }
        return true;
    }

    DWORD_PTR conv_mode = 0;
    if (::SendMessageTimeoutW(
            status.ime_hwnd, WM_IME_CONTROL, kImcGetConversionMode, 0,
            SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &conv_mode) != 0 &&
        (conv_mode & IME_CMODE_NATIVE) != 0) {
        conv_mode &= ~static_cast<DWORD_PTR>(IME_CMODE_NATIVE);
        (void)::SendMessageTimeoutW(
            status.ime_hwnd, WM_IME_CONTROL, kImcSetConversionMode,
            static_cast<LPARAM>(conv_mode),
            SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &dummy);
    }
    return ::SendMessageTimeoutW(
               status.ime_hwnd, WM_IME_CONTROL, kImcSetOpenStatus, 0,
               SMTO_ABORTIFHUNG | SMTO_NORMAL, 80, &dummy) != 0;
}

bool SetForegroundImeFullWidth(HWND target_hwnd, bool full_width) noexcept {
    return SetForegroundImeConversionBit(target_hwnd, IME_CMODE_FULLSHAPE, full_width);
}

bool SetForegroundImeChinesePunctuation(HWND target_hwnd, bool chinese_punct) noexcept {
    return SetForegroundImeConversionBit(target_hwnd, IME_CMODE_SYMBOL, chinese_punct);
}

bool SwitchForegroundToInputProfile(HWND target_hwnd, const InputProfileEntry& entry) noexcept {
    DWORD fg_tid = 0;
    HWND focus_hwnd = ResolveFocusWindow(target_hwnd, fg_tid);
    const HKL current_fg_hkl = (fg_tid != 0) ? ::GetKeyboardLayout(fg_tid) : nullptr;
    const LANGID current_fg_lang = (current_fg_hkl != nullptr)
        ? LOWORD(reinterpret_cast<ULONG_PTR>(current_fg_hkl))
        : 0u;

    // 1. TSF TIP profile (contains '{'): activate via ITfInputProcessorProfileMgr with active TSF thread
    if (entry.is_ime) {
        uint16_t lang_id = 0;
        CLSID clsid{};
        GUID guid_profile{};
        if (ParseTipGuids(entry.id, lang_id, clsid, guid_profile)) {
            bool activated = false;
            {
                ScopedTsfThreadActivation tsf_guard;
                Microsoft::WRL::ComPtr<ITfInputProcessorProfileMgr> mgr;
                if (SUCCEEDED(::CoCreateInstance(
                        CLSID_TF_InputProcessorProfiles,
                        nullptr,
                        CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&mgr))) &&
                    mgr) {
                    const HRESULT hr = mgr->ActivateProfile(
                        TF_PROFILETYPE_INPUTPROCESSOR,
                        lang_id,
                        clsid,
                        guid_profile,
                        nullptr,
                        TF_IPPMF_FORSESSION |
                            TF_IPPMF_DONTCARECURRENTINPUTLANGUAGE |
                            TF_IPPMF_ENABLEPROFILE);
                    activated = SUCCEEDED(hr);
                }
            }
            // Only post WM_INPUTLANGCHANGEREQUEST when the foreground thread is still on a different language
            // (avoids overriding the newly activated TIP with a plain keyboard layout of the same language).
            if (focus_hwnd != nullptr && ::IsWindow(focus_hwnd) && current_fg_lang != lang_id) {
                std::array<HKL, 32> hkls{};
                const int cnt = ::GetKeyboardLayoutList(static_cast<int>(hkls.size()), hkls.data());
                HKL preferred_hkl = nullptr;
                HKL fallback_hkl = nullptr;
                for (int i = 0; i < cnt; ++i) {
                    const ULONG_PTR raw_hkl = reinterpret_cast<ULONG_PTR>(hkls[i]);
                    if (LOWORD(raw_hkl) != lang_id) {
                        continue;
                    }
                    if (HIWORD(raw_hkl) == lang_id) {
                        preferred_hkl = hkls[i];
                        break;
                    }
                    if (fallback_hkl == nullptr && HIWORD(raw_hkl) != 0x0409u) {
                        fallback_hkl = hkls[i];
                    } else if (fallback_hkl == nullptr) {
                        fallback_hkl = hkls[i];
                    }
                }
                const HKL best_hkl = (preferred_hkl != nullptr) ? preferred_hkl : fallback_hkl;
                if (best_hkl != nullptr) {
                    ::PostMessageW(
                        focus_hwnd,
                        WM_INPUTLANGCHANGEREQUEST,
                        0,
                        reinterpret_cast<LPARAM>(best_hkl));
                }
            }
            return activated;
        }
    }

    // 2. Keyboard layout (KLID): match loaded HKL accurately (preserves cross-language KLIDs like 0804:00000409)
    std::wstring klid;
    uint16_t klid_low16 = 0;
    if (ParseKlidHex(entry.id, klid)) {
        klid_low16 = static_cast<uint16_t>(std::wcstoul(klid.c_str(), nullptr, 16) & 0xFFFFu);
    }

    HKL target_hkl = nullptr;
    {
        std::array<HKL, 32> hkls{};
        const int cnt = ::GetKeyboardLayoutList(static_cast<int>(hkls.size()), hkls.data());
        for (int i = 0; i < cnt; ++i) {
            const ULONG_PTR raw_hkl = reinterpret_cast<ULONG_PTR>(hkls[i]);
            if (entry.lang_id != 0 && LOWORD(raw_hkl) != entry.lang_id) {
                continue;
            }
            if (klid_low16 != 0 && HIWORD(raw_hkl) == klid_low16) {
                target_hkl = hkls[i];
                break;
            }
            if (target_hkl == nullptr) {
                target_hkl = hkls[i];
            }
        }
    }
    if (target_hkl == nullptr && !klid.empty() &&
        (entry.lang_id == 0 || entry.lang_id == klid_low16)) {
        target_hkl = ::LoadKeyboardLayoutW(klid.c_str(), KLF_NOTELLSHELL | KLF_SUBSTITUTE_OK);
    }

    if (target_hkl == nullptr) {
        return false;
    }

    const uint16_t target_lang = (entry.lang_id != 0)
        ? entry.lang_id
        : LOWORD(reinterpret_cast<ULONG_PTR>(target_hkl));

    bool activated = false;
    {
        ScopedTsfThreadActivation tsf_guard;
        Microsoft::WRL::ComPtr<ITfInputProcessorProfileMgr> mgr;
        if (SUCCEEDED(::CoCreateInstance(
                CLSID_TF_InputProcessorProfiles,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&mgr))) &&
            mgr) {
            const HRESULT hr = mgr->ActivateProfile(
                TF_PROFILETYPE_KEYBOARDLAYOUT,
                target_lang,
                GUID_NULL,
                GUID_NULL,
                target_hkl,
                TF_IPPMF_FORSESSION | TF_IPPMF_DONTCARECURRENTINPUTLANGUAGE);
            activated = SUCCEEDED(hr);
        }
    }

    if (focus_hwnd != nullptr && ::IsWindow(focus_hwnd) && current_fg_hkl != target_hkl) {
        ::PostMessageW(
            focus_hwnd,
            WM_INPUTLANGCHANGEREQUEST,
            0,
            reinterpret_cast<LPARAM>(target_hkl));
    }
    return activated || (focus_hwnd != nullptr);
}

} // namespace liteshell::os
