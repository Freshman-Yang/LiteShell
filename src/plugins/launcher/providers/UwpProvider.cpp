#include "plugins/launcher/providers/UwpProvider.h"

#include "core/text/PinyinMatcher.h"
#include "os/pch.h"
#include <appmodel.h>
#include <filesystem>
#include <string>
#include <vector>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Management.Deployment.h>

namespace liteshell::plugins::launcher {

namespace {

[[nodiscard]] inline bool StartsWithCaseInsensitive(
    std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    return ::FindStringOrdinal(
               FIND_FROMSTART,
               str.data(),
               static_cast<int>(prefix.size()),
               prefix.data(),
               static_cast<int>(prefix.size()),
               TRUE) == 0;
}

[[nodiscard]] inline bool EqualsCaseInsensitive(
    std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return ::FindStringOrdinal(
               FIND_FROMSTART,
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == 0;
}

[[nodiscard]] inline bool ContainsCaseInsensitive(
    std::wstring_view str, std::wstring_view sub) noexcept {
    if (sub.empty()) {
        return true;
    }
    if (str.size() < sub.size()) {
        return false;
    }
    return ::FindStringOrdinal(
               FIND_FROMSTART,
               str.data(),
               static_cast<int>(str.size()),
               sub.data(),
               static_cast<int>(sub.size()),
               TRUE) >= 0;
}

struct UwpBuiltinAliasEntry {
    std::wstring_view package_prefix;
    const wchar_t* aliases;
};

constexpr UwpBuiltinAliasEntry kBuiltinUwpAliases[] = {
    {L"Microsoft.Paint", L"mspaint paint pbrush"},
    {L"Microsoft.WindowsCalculator", L"calc calculator"},
    {L"Microsoft.ScreenSketch", L"snip snippingtool screenshot"},
    {L"Microsoft.WindowsTerminal", L"wt terminal cmd powershell console"},
    {L"Microsoft.WindowsNotepad", L"notepad"},
    {L"Microsoft.WindowsAlarms", L"clock alarm timer"},
    {L"Microsoft.SecHealthUI", L"defender security windowsdefender"},
    {L"Microsoft.Windows.Photos", L"photos picture image"},
    {L"Microsoft.WindowsCamera", L"camera webcam"},
    {L"Microsoft.WindowsSoundRecorder", L"recorder soundrecorder voicerecorder"},
    {L"Microsoft.WindowsStore", L"store msstore wsreset"},
    {L"Microsoft.MicrosoftStickyNotes", L"stickynotes notes"},
    {L"Microsoft.Todos", L"todo task"},
    {L"Microsoft.BingWeather", L"weather"},
    {L"Microsoft.ZuneMusic", L"music mediaplayer"},
    {L"Microsoft.ZuneVideo", L"video movies"},
    {L"Microsoft.WindowsFeedbackHub", L"feedback"},
    {L"Microsoft.WindowsMaps", L"maps"},
    {L"Microsoft.GetHelp", L"gethelp help"},
    {L"Microsoft.PowerAutomateDesktop", L"powerautomate flow"},
    {L"Microsoft.OutlookForWindows", L"outlook mail"},
    {L"MicrosoftCorporationII.QuickAssist", L"quickassist"},
    {L"Microsoft.GamingApp", L"xbox gaming"},
    {L"Microsoft.XboxGamingOverlay", L"gamebar xbox"},
};

[[nodiscard]] const wchar_t* MatchBuiltinUwpAliases(std::wstring_view pkg_name) noexcept {
    for (const auto& entry : kBuiltinUwpAliases) {
        if (StartsWithCaseInsensitive(pkg_name, entry.package_prefix)) {
            return entry.aliases;
        }
    }
    return nullptr;
}

[[nodiscard]] std::wstring_view ExtractCleanUwpPackageName(std::wstring_view pkg_name) noexcept {
    static constexpr std::wstring_view kRedundantPrefixes[] = {
        L"MicrosoftCorporationII.",
        L"Microsoft.",
        L"Windows.",
    };

    bool stripped = true;
    while (stripped) {
        stripped = false;
        for (const auto& prefix : kRedundantPrefixes) {
            if (StartsWithCaseInsensitive(pkg_name, prefix) && pkg_name.size() > prefix.size()) {
                pkg_name.remove_prefix(prefix.size());
                stripped = true;
                break;
            }
        }
    }
    return pkg_name;
}

void PopulateUwpKeywords(SearchItem& item) {
    const std::wstring_view aumid_view(item.action_path);
    const size_t underscore_pos = aumid_view.find(L'_');
    const std::wstring_view raw_pkg_name =
        (underscore_pos != std::wstring_view::npos) ? aumid_view.substr(0, underscore_pos)
                                                    : aumid_view;
    if (!raw_pkg_name.empty()) {
        item.keywords = MatchBuiltinUwpAliases(raw_pkg_name);
        const std::wstring_view clean_pkg_name = ExtractCleanUwpPackageName(raw_pkg_name);
        if (!clean_pkg_name.empty() && !EqualsCaseInsensitive(clean_pkg_name, item.name)) {
            item.extra_keywords.assign(clean_pkg_name);
        }
    }
}

[[nodiscard]] inline bool EqualsIgnoreCaseAscii(
    std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring Utf8ToWideSimple(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    const int written = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    if (written <= 0) {
        return {};
    }
    return wide;
}

[[nodiscard]] std::wstring QueryPackageInstallDir(const wchar_t* package_full_name) {
    if (package_full_name == nullptr || package_full_name[0] == L'\0') {
        return {};
    }
    auto query_fn = [&](auto api_fn) -> std::wstring {
        UINT32 cch = 0;
        if (api_fn(package_full_name, &cch, nullptr) != ERROR_INSUFFICIENT_BUFFER ||
            cch == 0 || cch > 32768u) {
            return {};
        }
        std::wstring buf(cch, L'\0');
        UINT32 actual = cch;
        if (api_fn(package_full_name, &actual, buf.data()) != ERROR_SUCCESS) {
            return {};
        }
        const size_t len = ::wcsnlen(buf.data(), buf.size());
        buf.resize(len);
        return buf;
    };
    if (std::wstring dir = query_fn(&::GetPackagePathByFullName); !dir.empty()) {
        return dir;
    }
    return query_fn(&::GetStagedPackagePathByFullName);
}

// Reads AppxManifest.xml and returns Application Id values that are Desktop Bridge /
// packaged Win32 apps (EntryPoint="Windows.FullTrustApplication" or
// RuntimeBehavior="packagedClassicApp" / "win32App"), excluding pure CoreWindow UWPs
// that cannot create top-level frames when ImmersiveShell is absent.
[[nodiscard]] std::vector<std::wstring> ExtractDesktopBridgeAppIds(
    const wchar_t* package_full_name) {
    std::vector<std::wstring> app_ids;
    const std::wstring install_dir = QueryPackageInstallDir(package_full_name);
    if (install_dir.empty()) {
        return app_ids;
    }

    const std::filesystem::path manifest_path =
        std::filesystem::path(install_dir) / L"AppxManifest.xml";
    HANDLE h_file = ::CreateFileW(
        manifest_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h_file == INVALID_HANDLE_VALUE) {
        return app_ids;
    }

    LARGE_INTEGER file_size{};
    if (!::GetFileSizeEx(h_file, &file_size) ||
        file_size.QuadPart <= 0 ||
        file_size.QuadPart > (2LL * 1024 * 1024)) {
        ::CloseHandle(h_file);
        return app_ids;
    }

    std::string xml(static_cast<size_t>(file_size.QuadPart), '\0');
    DWORD bytes_read = 0;
    const BOOL read_ok = ::ReadFile(
        h_file, xml.data(), static_cast<DWORD>(xml.size()), &bytes_read, nullptr);
    ::CloseHandle(h_file);
    if (!read_ok || bytes_read == 0) {
        return app_ids;
    }
    xml.resize(bytes_read);

    const std::string_view sv(xml);
    size_t pos = 0;
    while (pos < sv.size()) {
        const size_t lt = sv.find("<Application", pos);
        if (lt == std::string_view::npos) {
            break;
        }
        const size_t after_tag = lt + 12; // strlen("<Application")
        if (after_tag >= sv.size()) {
            break;
        }
        // Reject "<Applications>" container tag; require whitespace after "<Application"
        const char next_ch = sv[after_tag];
        if (next_ch != ' ' && next_ch != '\t' && next_ch != '\r' && next_ch != '\n') {
            pos = after_tag;
            continue;
        }

        // Find end '>' of opening <Application ...> tag while respecting quotes
        size_t gt = after_tag;
        char in_quote = '\0';
        while (gt < sv.size()) {
            const char ch = sv[gt];
            if (in_quote != '\0') {
                if (ch == in_quote) {
                    in_quote = '\0';
                }
            } else if (ch == '"' || ch == '\'') {
                in_quote = ch;
            } else if (ch == '>') {
                break;
            }
            ++gt;
        }
        if (gt >= sv.size()) {
            break;
        }

        const std::string_view tag_attrs = sv.substr(after_tag, gt - after_tag);
        std::string_view id_val;
        std::string_view entry_point_val;
        std::string_view runtime_behavior_val;

        size_t p = 0;
        while (p < tag_attrs.size()) {
            while (p < tag_attrs.size() &&
                   (tag_attrs[p] == ' ' || tag_attrs[p] == '\t' ||
                    tag_attrs[p] == '\r' || tag_attrs[p] == '\n' || tag_attrs[p] == '/')) {
                ++p;
            }
            if (p >= tag_attrs.size()) {
                break;
            }
            const size_t name_start = p;
            while (p < tag_attrs.size() &&
                   tag_attrs[p] != '=' && tag_attrs[p] != ' ' &&
                   tag_attrs[p] != '\t' && tag_attrs[p] != '\r' && tag_attrs[p] != '\n') {
                ++p;
            }
            std::string_view attr_name = tag_attrs.substr(name_start, p - name_start);
            if (const size_t colon = attr_name.rfind(':'); colon != std::string_view::npos) {
                attr_name.remove_prefix(colon + 1);
            }

            while (p < tag_attrs.size() &&
                   (tag_attrs[p] == ' ' || tag_attrs[p] == '\t' ||
                    tag_attrs[p] == '\r' || tag_attrs[p] == '\n')) {
                ++p;
            }
            if (p >= tag_attrs.size() || tag_attrs[p] != '=') {
                continue;
            }
            ++p; // skip '='
            while (p < tag_attrs.size() &&
                   (tag_attrs[p] == ' ' || tag_attrs[p] == '\t' ||
                    tag_attrs[p] == '\r' || tag_attrs[p] == '\n')) {
                ++p;
            }
            if (p >= tag_attrs.size() || (tag_attrs[p] != '"' && tag_attrs[p] != '\'')) {
                continue;
            }
            const char q = tag_attrs[p++];
            const size_t val_start = p;
            while (p < tag_attrs.size() && tag_attrs[p] != q) {
                ++p;
            }
            const std::string_view attr_val = tag_attrs.substr(val_start, p - val_start);
            if (p < tag_attrs.size()) {
                ++p; // skip closing quote
            }

            if (EqualsIgnoreCaseAscii(attr_name, "Id")) {
                id_val = attr_val;
            } else if (EqualsIgnoreCaseAscii(attr_name, "EntryPoint")) {
                entry_point_val = attr_val;
            } else if (EqualsIgnoreCaseAscii(attr_name, "RuntimeBehavior")) {
                runtime_behavior_val = attr_val;
            }
        }

        const bool is_desktop_bridge =
            EqualsIgnoreCaseAscii(entry_point_val, "Windows.FullTrustApplication") ||
            EqualsIgnoreCaseAscii(runtime_behavior_val, "packagedClassicApp") ||
            EqualsIgnoreCaseAscii(runtime_behavior_val, "win32App");
        if (is_desktop_bridge && !id_val.empty()) {
            std::wstring wide_id = Utf8ToWideSimple(id_val);
            if (!wide_id.empty()) {
                app_ids.push_back(std::move(wide_id));
            }
        }

        pos = gt + 1;
    }

    return app_ids;
}

} // namespace

std::vector<SearchItem> UwpProvider::ScanUwpApps(const std::atomic<bool>* alive_flag) {
    std::vector<SearchItem> uwp_apps;
    uwp_apps.reserve(32);

    try {
        winrt::Windows::Management::Deployment::PackageManager pkg_manager;
        auto packages = pkg_manager.FindPackagesForUser(L"");
        for (auto const& package : packages) {
            if (alive_flag != nullptr && !alive_flag->load(std::memory_order_acquire)) {
                break;
            }
            try {
                if (package.IsFramework() || package.IsResourcePackage() || package.IsStub()) {
                    continue;
                }
                // Exclude inbox System shell host packages (e.g. ImmersiveControlPanel,
                // MicrosoftWindows.Client.CBS WindowsBackup/WebExperienceHost, Client.CoreAI).
                if (package.SignatureKind() ==
                    winrt::Windows::ApplicationModel::PackageSignatureKind::System) {
                    continue;
                }

                const auto full_name = package.Id().FullName();
                const std::vector<std::wstring> desktop_bridge_ids =
                    ExtractDesktopBridgeAppIds(full_name.c_str());
                if (desktop_bridge_ids.empty()) {
                    continue;
                }

                auto app_entries = package.GetAppListEntriesAsync().get();
                for (auto const& entry : app_entries) {
                    if (!entry) {
                        continue;
                    }
                    try {
                        auto display_name = entry.DisplayInfo().DisplayName();
                        auto aumid = entry.AppUserModelId();
                        if (display_name.empty() || aumid.empty()) {
                            continue;
                        }
                        const std::wstring_view aumid_view(aumid.data(), aumid.size());
                        if (ContainsCaseInsensitive(aumid_view, L"windows.immersivecontrolpanel")) {
                            continue;
                        }

                        const size_t bang = aumid_view.find(L'!');
                        if (bang == std::wstring_view::npos || bang + 1 >= aumid_view.size()) {
                            continue;
                        }
                        const std::wstring_view entry_app_id = aumid_view.substr(bang + 1);
                        bool allowed_app = false;
                        for (const auto& allowed_id : desktop_bridge_ids) {
                            if (EqualsCaseInsensitive(entry_app_id, allowed_id)) {
                                allowed_app = true;
                                break;
                            }
                        }
                        if (!allowed_app) {
                            continue;
                        }

                        SearchItem item;
                        item.name.assign(display_name.data(), display_name.size());
                        item.pinyin = core::PinyinMatcher::GetCamelPinyin(item.name);
                        item.type = AppItemType::UWP;
                        item.action_path.assign(aumid_view);
                        PopulateUwpKeywords(item);

                        uwp_apps.push_back(std::move(item));
                    } catch (...) {
                    }
                }
            } catch (...) {
            }
        }
    } catch (...) {
    }

    winrt::clear_factory_cache();
    ::CoFreeUnusedLibrariesEx(0, 0);

    return uwp_apps;
}

} // namespace liteshell::plugins::launcher
