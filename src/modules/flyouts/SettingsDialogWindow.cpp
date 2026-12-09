#include "os/pch.h"
#include "SettingsDialogWindow.h"
#include "common/I18n.h"
#include "common/Logger.h"
#include "shell_view/ShellContextExtensionManager.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ItemCheckboxPainter.h"
#include "ui/controls/MessageDialogWindow.h"
#include "ui/controls/ScrollBarControl.h"

#include <knownfolders.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/base.h>

namespace liteshell::modules {

namespace {

constexpr wchar_t kSettingsDialogWindowClass[] = L"LiteShell_SettingsDialogWnd";
constexpr wchar_t kPersonalizeRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
constexpr UINT_PTR kResolutionRevertTimerId = 0x5101;
constexpr UINT_PTR kInlineToastTimerId = 0x5102;
constexpr int32_t kResolutionRevertTimeoutSeconds = 15;

constexpr float kHeaderHeightDip = 46.0f;
constexpr float kDefaultSidebarWidthDip = 186.0f;
constexpr float kMinSidebarWidthDip = 152.0f;
constexpr float kMaxSidebarWidthDip = 224.0f;
constexpr float kCloseBtnWidthDip = 44.0f;
constexpr float kCloseBtnHeightDip = 32.0f;

constexpr float kNavRowHeightDip = 38.0f;
constexpr float kNavRowGapDip = 4.0f;
constexpr float kNavHorzInsetDip = 10.0f;

constexpr float kContentPadHorzDip = 18.0f;
constexpr float kContentPadTopDip = 6.0f;
constexpr float kContentPadBottomDip = 18.0f;
constexpr float kSectionHeaderHeightDip = 32.0f;
constexpr float kCardRowCompactHeightDip = 48.0f;
constexpr float kCardRowHeightDip = 54.0f;
constexpr float kCardRowTallHeightDip = 60.0f;
constexpr float kCardGapDip = 6.0f;
constexpr float kCardRadiusDip = 6.0f;

struct ScopedFlagGuard final {
    bool& flag;
    bool prev;
    explicit ScopedFlagGuard(bool& target) noexcept : flag(target), prev(target) {
        flag = true;
    }
    ~ScopedFlagGuard() noexcept {
        flag = prev;
    }
    ScopedFlagGuard(const ScopedFlagGuard&) = delete;
    ScopedFlagGuard& operator=(const ScopedFlagGuard&) = delete;
};

[[nodiscard]] bool EqualsIgnoreCaseAsciiLocal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] std::wstring ExtractFolderLeafName(std::wstring_view path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.remove_suffix(1);
    }
    const size_t sep = path.find_last_of(L"\\/");
    if (sep != std::wstring_view::npos && sep + 1 < path.size()) {
        return std::wstring(path.substr(sep + 1));
    }
    return std::wstring(path);
}

[[nodiscard]] std::wstring ResolveScanRootDisplayTitle(
    const std::wstring& path,
    const std::vector<core::LauncherDefaultScanSource>& defaults) {
    for (const auto& def : defaults) {
        if (::_wcsicmp(def.path.c_str(), path.c_str()) == 0) {
            if (EqualsIgnoreCaseAsciiLocal(def.id, "common_programs")) {
                return std::wstring(TrZhEn(L"系统开始菜单程序组", L"System Start Menu Programs"));
            }
            if (EqualsIgnoreCaseAsciiLocal(def.id, "user_programs")) {
                return std::wstring(TrZhEn(L"个人开始菜单程序组", L"User Start Menu Programs"));
            }
            if (EqualsIgnoreCaseAsciiLocal(def.id, "public_desktop")) {
                return std::wstring(TrZhEn(L"公共桌面", L"Public Desktop"));
            }
            if (EqualsIgnoreCaseAsciiLocal(def.id, "user_desktop")) {
                return std::wstring(TrZhEn(L"个人桌面", L"Personal Desktop"));
            }
        }
    }
    return ExtractFolderLeafName(path);
}

[[nodiscard]] std::optional<std::wstring> RunShellFileOrFolderDialog(
    HWND owner_hwnd,
    bool pick_folder,
    const std::wstring& title,
    const std::wstring& initial_path,
    bool images_only = true) {
    std::optional<std::wstring> chosen;
    Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
    if (FAILED(::CoCreateInstance(
            CLSID_FileOpenDialog,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&dlg))) ||
        dlg == nullptr) {
        return std::nullopt;
    }

    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        DWORD desired = opts | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT;
        if (pick_folder) {
            desired |= FOS_PICKFOLDERS;
        } else {
            desired |= FOS_FILEMUSTEXIST;
        }
        (void)dlg->SetOptions(desired);
    }

    if (!title.empty()) {
        (void)dlg->SetTitle(title.c_str());
    }

    if (!pick_folder) {
        const std::wstring all_label(TrZhEn(L"所有文件", L"All Files"));
        if (images_only) {
            const std::wstring img_label(TrZhEn(L"图片文件", L"Image Files"));
            const COMDLG_FILTERSPEC filters[2] = {
                {img_label.c_str(), L"*.jpg;*.jpeg;*.png;*.bmp;*.webp;*.jfif"},
                {all_label.c_str(), L"*.*"},
            };
            (void)dlg->SetFileTypes(2, filters);
            (void)dlg->SetFileTypeIndex(1);
        } else {
            const COMDLG_FILTERSPEC filters[1] = {
                {all_label.c_str(), L"*.*"},
            };
            (void)dlg->SetFileTypes(1, filters);
            (void)dlg->SetFileTypeIndex(1);
        }
    }

    if (!initial_path.empty()) {
        std::error_code ec;
        std::filesystem::path init_fs(initial_path);
        if (!std::filesystem::is_directory(init_fs, ec)) {
            init_fs = init_fs.parent_path();
        }
        if (!init_fs.empty() && std::filesystem::exists(init_fs, ec)) {
            Microsoft::WRL::ComPtr<IShellItem> folder_item;
            if (SUCCEEDED(::SHCreateItemFromParsingName(
                    init_fs.c_str(), nullptr, IID_PPV_ARGS(&folder_item))) &&
                folder_item != nullptr) {
                (void)dlg->SetDefaultFolder(folder_item.Get());
            }
        }
    }

    ::AllowSetForegroundWindow(ASFW_ANY);
    const HWND modal_parent =
        (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
    if (SUCCEEDED(dlg->Show(modal_parent))) {
        Microsoft::WRL::ComPtr<IShellItem> result_item;
        if (SUCCEEDED(dlg->GetResult(&result_item)) && result_item != nullptr) {
            PWSTR psz_path = nullptr;
            if (SUCCEEDED(result_item->GetDisplayName(SIGDN_FILESYSPATH, &psz_path)) &&
                psz_path != nullptr) {
                chosen.emplace(psz_path);
                ::CoTaskMemFree(psz_path);
            }
        }
    }

    return chosen;
}

[[nodiscard]] uint8_t FloatChannelToByte(float c) noexcept {
    const int val = static_cast<int>(std::lround(std::clamp(c, 0.0f, 1.0f) * 255.0f));
    return static_cast<uint8_t>(std::clamp(val, 0, 255));
}

[[nodiscard]] std::string FormatColorHex(ColorRgba color) {
    return std::format(
        "#{:02X}{:02X}{:02X}",
        static_cast<unsigned int>(FloatChannelToByte(color.r)),
        static_cast<unsigned int>(FloatChannelToByte(color.g)),
        static_cast<unsigned int>(FloatChannelToByte(color.b)));
}

[[nodiscard]] std::wstring FormatColorHexW(ColorRgba color) {
    return std::format(
        L"#{:02X}{:02X}{:02X}",
        static_cast<unsigned int>(FloatChannelToByte(color.r)),
        static_cast<unsigned int>(FloatChannelToByte(color.g)),
        static_cast<unsigned int>(FloatChannelToByte(color.b)));
}

[[nodiscard]] bool SameRgbBytes(ColorRgba a, ColorRgba b) noexcept {
    return FloatChannelToByte(a.r) == FloatChannelToByte(b.r) &&
           FloatChannelToByte(a.g) == FloatChannelToByte(b.g) &&
           FloatChannelToByte(a.b) == FloatChannelToByte(b.b);
}

struct HsvColor {
    float h = 0.0f; // [0, 360)
    float s = 0.0f; // [0, 1]
    float v = 0.0f; // [0, 1]
};

[[nodiscard]] HsvColor RgbToHsv(ColorRgba color) noexcept {
    const float r = std::clamp(color.r, 0.0f, 1.0f);
    const float g = std::clamp(color.g, 0.0f, 1.0f);
    const float b = std::clamp(color.b, 0.0f, 1.0f);

    const float max_c = (std::max)(r, (std::max)(g, b));
    const float min_c = (std::min)(r, (std::min)(g, b));
    const float delta = max_c - min_c;

    HsvColor out{};
    out.v = max_c;
    out.s = (max_c > 1e-6f) ? (delta / max_c) : 0.0f;
    if (delta <= 1e-6f) {
        out.h = 0.0f;
    } else if (max_c == r) {
        out.h = 60.0f * std::fmod(((g - b) / delta), 6.0f);
        if (out.h < 0.0f) {
            out.h += 360.0f;
        }
    } else if (max_c == g) {
        out.h = 60.0f * (((b - r) / delta) + 2.0f);
    } else {
        out.h = 60.0f * (((r - g) / delta) + 4.0f);
    }
    return out;
}

[[nodiscard]] ColorRgba HsvToRgb(float h, float s, float v) noexcept {
    float hue = std::fmod(h, 360.0f);
    if (hue < 0.0f) {
        hue += 360.0f;
    }
    const float sat = std::clamp(s, 0.0f, 1.0f);
    const float val = std::clamp(v, 0.0f, 1.0f);

    const float c = val * sat;
    const float h_sector = hue / 60.0f;
    const float x = c * (1.0f - std::fabs(std::fmod(h_sector, 2.0f) - 1.0f));
    const float m = val - c;

    float r1 = 0.0f;
    float g1 = 0.0f;
    float b1 = 0.0f;
    if (h_sector < 1.0f) {
        r1 = c; g1 = x; b1 = 0.0f;
    } else if (h_sector < 2.0f) {
        r1 = x; g1 = c; b1 = 0.0f;
    } else if (h_sector < 3.0f) {
        r1 = 0.0f; g1 = c; b1 = x;
    } else if (h_sector < 4.0f) {
        r1 = 0.0f; g1 = x; b1 = c;
    } else if (h_sector < 5.0f) {
        r1 = x; g1 = 0.0f; b1 = c;
    } else {
        r1 = c; g1 = 0.0f; b1 = x;
    }
    return ColorRgba{r1 + m, g1 + m, b1 + m, 1.0f};
}

[[nodiscard]] std::optional<ColorRgba> ParseHexColorW(std::wstring_view raw) noexcept {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) {
        raw.remove_suffix(1);
    }
    if (!raw.empty() && raw.front() == L'#') {
        raw.remove_prefix(1);
    }
    if (raw.size() != 6) {
        return std::nullopt;
    }
    auto nibble = [](wchar_t ch) noexcept -> int {
        if (ch >= L'0' && ch <= L'9') return ch - L'0';
        if (ch >= L'a' && ch <= L'f') return 10 + (ch - L'a');
        if (ch >= L'A' && ch <= L'F') return 10 + (ch - L'A');
        return -1;
    };
    int d[6]{};
    for (size_t i = 0; i < 6; ++i) {
        d[i] = nibble(raw[i]);
        if (d[i] < 0) {
            return std::nullopt;
        }
    }
    const uint8_t r = static_cast<uint8_t>((d[0] << 4) | d[1]);
    const uint8_t g = static_cast<uint8_t>((d[2] << 4) | d[3]);
    const uint8_t b = static_cast<uint8_t>((d[4] << 4) | d[5]);
    return ColorRgba::FromBytes(r, g, b, 255);
}

[[nodiscard]] std::optional<uint8_t> ParseByteChannelW(std::wstring_view raw) noexcept {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) {
        raw.remove_suffix(1);
    }
    if (raw.empty() || raw.size() > 3) {
        return std::nullopt;
    }
    int acc = 0;
    for (wchar_t ch : raw) {
        if (ch < L'0' || ch > L'9') {
            return std::nullopt;
        }
        acc = acc * 10 + static_cast<int>(ch - L'0');
    }
    if (acc < 0 || acc > 255) {
        return std::nullopt;
    }
    return static_cast<uint8_t>(acc);
}

constexpr size_t kColorPickerPresetCount = 8;

[[nodiscard]] const std::array<ColorRgba, kColorPickerPresetCount>& GetAccentColorPresets() noexcept {
    static const std::array<ColorRgba, kColorPickerPresetCount> kPresets = {
        ColorRgba::FromHex("#0078D4"),
        ColorRgba::FromHex("#0099BC"),
        ColorRgba::FromHex("#107C10"),
        ColorRgba::FromHex("#FFB900"),
        ColorRgba::FromHex("#F7630C"),
        ColorRgba::FromHex("#E74856"),
        ColorRgba::FromHex("#E3008C"),
        ColorRgba::FromHex("#744DA9"),
    };
    return kPresets;
}

[[nodiscard]] const std::array<ColorRgba, kColorPickerPresetCount>& GetSolidWallpaperPresets() noexcept {
    static const std::array<ColorRgba, kColorPickerPresetCount> kPresets = {
        ColorRgba::FromHex("#1E1E2E"),
        ColorRgba::FromHex("#0F172A"),
        ColorRgba::FromHex("#18181B"),
        ColorRgba::FromHex("#0F292E"),
        ColorRgba::FromHex("#172554"),
        ColorRgba::FromHex("#2E1065"),
        ColorRgba::FromHex("#14532D"),
        ColorRgba::FromHex("#E2E8F0"),
    };
    return kPresets;
}

[[nodiscard]] std::wstring_view FormatWallpaperFitLabel(core::WallpaperFitMode fit) noexcept {
    switch (fit) {
        case core::WallpaperFitMode::Fit:
            return TrZhEn(L"适应", L"Fit");
        case core::WallpaperFitMode::Stretch:
            return TrZhEn(L"拉伸", L"Stretch");
        case core::WallpaperFitMode::Tile:
            return TrZhEn(L"平铺", L"Tile");
        case core::WallpaperFitMode::Center:
            return TrZhEn(L"居中", L"Center");
        case core::WallpaperFitMode::Fill:
        default:
            return TrZhEn(L"填充", L"Fill");
    }
}

[[nodiscard]] const char* WallpaperFitModeToConfigString(core::WallpaperFitMode fit) noexcept {
    switch (fit) {
        case core::WallpaperFitMode::Fit:
            return "fit";
        case core::WallpaperFitMode::Stretch:
            return "stretch";
        case core::WallpaperFitMode::Tile:
            return "tile";
        case core::WallpaperFitMode::Center:
            return "center";
        case core::WallpaperFitMode::Fill:
        default:
            return "fill";
    }
}

[[nodiscard]] std::wstring_view FormatOrientationLabel(uint32_t orientation) noexcept {
    switch (orientation) {
        case DMDO_90:
            return TrZhEn(L"纵向", L"Portrait");
        case DMDO_180:
            return TrZhEn(L"横向（翻转）", L"Landscape (flipped)");
        case DMDO_270:
            return TrZhEn(L"纵向（翻转）", L"Portrait (flipped)");
        case DMDO_DEFAULT:
        default:
            return TrZhEn(L"横向", L"Landscape");
    }
}

[[nodiscard]] std::wstring FormatPowerPerformanceModeLabel(os::PowerPerformanceMode mode) {
    switch (mode) {
        case os::PowerPerformanceMode::BestPowerEfficiency:
            return std::wstring(TrZhEn(L"最佳能效", L"Best efficiency"));
        case os::PowerPerformanceMode::BestPerformance:
            return std::wstring(TrZhEn(L"最佳性能", L"Best performance"));
        case os::PowerPerformanceMode::Balanced:
        default:
            return std::wstring(TrZhEn(L"平衡", L"Balanced"));
    }
}

[[nodiscard]] std::wstring FormatTimeoutSecondsLabel(uint32_t seconds) {
    if (seconds == 0u) {
        return std::wstring(TrZhEn(L"从不", L"Never"));
    }
    if (seconds < 60u) {
        return I18n::IsEnglish()
            ? std::format(L"{} sec", seconds)
            : ZhUiStr(std::format(L"{} 秒", seconds));
    }
    if (seconds % 3600u == 0u) {
        const uint32_t hours = seconds / 3600u;
        return I18n::IsEnglish()
            ? std::format(L"{} hr", hours)
            : ZhUiStr(std::format(L"{} 小时", hours));
    }
    if (seconds % 60u == 0u) {
        const uint32_t mins = seconds / 60u;
        return I18n::IsEnglish()
            ? std::format(L"{} min", mins)
            : ZhUiStr(std::format(L"{} 分钟", mins));
    }
    const uint32_t mins = seconds / 60u;
    const uint32_t rem = seconds % 60u;
    return I18n::IsEnglish()
        ? std::format(L"{}m {}s", mins, rem)
        : ZhUiStr(std::format(L"{} 分 {} 秒", mins, rem));
}

[[nodiscard]] std::wstring_view FormatTouchpadSensitivityLabel(uint32_t level) noexcept {
    switch (level) {
        case 0u:
            return TrZhEn(L"最高灵敏度", L"Most sensitive");
        case 1u:
            return TrZhEn(L"高灵敏度", L"High sensitivity");
        case 3u:
            return TrZhEn(L"低灵敏度", L"Low sensitivity");
        case 4u:
            return TrZhEn(L"最低灵敏度", L"Least sensitive");
        case 2u:
        default:
            return TrZhEn(L"中等灵敏度", L"Medium sensitivity");
    }
}

[[nodiscard]] std::wstring FormatTouchpadCursorSpeedLabel(uint32_t speed) {
    switch (speed) {
        case 4u:
            return std::wstring(TrZhEn(L"4 (慢)", L"4 (Slow)"));
        case 7u:
            return std::wstring(TrZhEn(L"7 (较慢)", L"7 (Slower)"));
        case 10u:
            return std::wstring(TrZhEn(L"10 (默认)", L"10 (Default)"));
        case 14u:
            return std::wstring(TrZhEn(L"14 (较快)", L"14 (Faster)"));
        case 18u:
            return std::wstring(TrZhEn(L"18 (快)", L"18 (Fast)"));
        default:
            return I18n::IsEnglish()
                ? std::format(L"{} (Custom)", speed)
                : ZhUiStr(std::format(L"{} (自定义)", speed));
    }
}

[[nodiscard]] std::wstring_view FormatTouchpadScrollDirectionLabel(bool reversed) noexcept {
    return reversed
        ? TrZhEn(L"向下移动向下滚动", L"Down motion scrolls down")
        : TrZhEn(L"向下移动向上滚动", L"Down motion scrolls up");
}

[[nodiscard]] std::wstring FormatPrinterSubtitle(const os::PrinterEntry& printer) {
    std::wstring status;
    if (printer.is_offline) {
        status = std::wstring(TrZhEn(L"离线", L"Offline"));
    } else if (printer.jobs_count > 0u) {
        status = I18n::IsEnglish()
            ? std::format(
                  L"{} {} pending",
                  printer.jobs_count,
                  printer.jobs_count == 1u ? L"job" : L"jobs")
            : ZhUiStr(std::format(L"{} 个等待任务", printer.jobs_count));
    } else if (printer.is_network) {
        status = std::wstring(TrZhEn(L"网络打印机", L"Network printer"));
    } else {
        status = std::wstring(TrZhEn(L"就绪", L"Ready"));
    }

    if (!printer.driver_name.empty()) {
        return std::format(L"{} \u00B7 {}", printer.driver_name, status);
    }
    return status;
}

[[nodiscard]] std::wstring_view FormatDoublePinyinSchemeLabel(uint32_t scheme) noexcept {
    switch (scheme) {
        case 0u:
            return TrZhEn(L"微软双拼", L"Microsoft");
        case 1u:
            return TrZhEn(L"智能 ABC", L"Zhineng ABC");
        case 2u:
            return TrZhEn(L"搜狗双拼", L"Sogou");
        case 3u:
            return TrZhEn(L"自然码", L"Ziranma");
        default:
            return TrZhEn(L"自定义方案", L"Custom scheme");
    }
}

[[nodiscard]] std::wstring FormatInputProfilesSummary(const os::InputSettingsSnapshot& snap) {
    if (snap.enabled_profiles.empty()) {
        return std::wstring(TrZhEn(L"未启用输入法", L"None enabled"));
    }
    const std::wstring_view sep = I18n::IsEnglish() ? L", " : L"、";
    std::wstring names;
    const size_t preview_count = (std::min)(snap.enabled_profiles.size(), static_cast<size_t>(2));
    for (size_t i = 0; i < preview_count; ++i) {
        if (i > 0) {
            names += sep;
        }
        names += snap.enabled_profiles[i].display_name;
    }
    if (snap.enabled_profiles.size() <= 2u) {
        return names;
    }
    if (I18n::IsEnglish()) {
        return std::format(L"{} (+{})", names, snap.enabled_profiles.size() - 2u);
    }
    return ZhUiStr(std::format(L"{} 等 {} 项", names, snap.enabled_profiles.size()));
}

[[nodiscard]] std::wstring FormatInputOverrideLabel(const os::InputSettingsSnapshot& snap) {
    if (snap.default_override_id.empty()) {
        return std::wstring(TrZhEn(L"跟随默认项", L"Follow default"));
    }
    for (const auto& p : snap.enabled_profiles) {
        if (::_wcsicmp(p.id.c_str(), snap.default_override_id.c_str()) == 0) {
            return p.display_name;
        }
    }
    return snap.default_override_id;
}

void LaunchHardwareTool(std::wstring target, std::wstring arguments = {}) {
    os::LaunchRequest req{};
    req.target = std::move(target);
    req.arguments = std::move(arguments);
    req.kind = os::LaunchTargetKind::Win32App;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

[[nodiscard]] std::filesystem::path ResolveDeployedUninstallScriptPath() {
    std::error_code ec;
    const std::filesystem::path exe_dir = os::FileSystemUtils::GetExecutableDirectory();
    if (!exe_dir.empty()) {
        const std::filesystem::path beside_exe = exe_dir / L"Uninstall.ps1";
        if (std::filesystem::is_regular_file(beside_exe, ec)) {
            return beside_exe;
        }
    }

    wchar_t pf_buf[MAX_PATH]{};
    DWORD len = ::GetEnvironmentVariableW(
        L"ProgramW6432", pf_buf, static_cast<DWORD>(std::size(pf_buf)));
    if (len == 0 || len >= std::size(pf_buf)) {
        len = ::GetEnvironmentVariableW(
            L"ProgramFiles", pf_buf, static_cast<DWORD>(std::size(pf_buf)));
    }
    const std::filesystem::path pf_root =
        (len > 0 && len < std::size(pf_buf))
            ? std::filesystem::path(std::wstring_view(pf_buf, len))
            : std::filesystem::path(L"C:\\Program Files");
    const std::filesystem::path standard_deploy = pf_root / L"LiteShell" / L"Uninstall.ps1";
    if (std::filesystem::is_regular_file(standard_deploy, ec)) {
        return standard_deploy;
    }

    return {};
}

[[nodiscard]] std::wstring QueryDefaultScreenshotsDirDisplay() {
    std::filesystem::path dir;
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Screenshots, 0, nullptr, &raw_path)) &&
        raw_path != nullptr && raw_path[0] != L'\0') {
        dir = raw_path;
    }
    if (raw_path != nullptr) {
        ::CoTaskMemFree(raw_path);
        raw_path = nullptr;
    }
    if (dir.empty()) {
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &raw_path)) &&
            raw_path != nullptr && raw_path[0] != L'\0') {
            dir = std::filesystem::path(raw_path) / L"Screenshots";
        }
        if (raw_path != nullptr) {
            ::CoTaskMemFree(raw_path);
            raw_path = nullptr;
        }
    }
    if (dir.empty()) {
        dir = os::FileSystemUtils::ResolveDataRootDirectory() / L"Screenshots";
    }
    return dir.wstring();
}

[[nodiscard]] std::wstring QueryDefaultScreenRecordingsDirDisplay() {
    const std::wstring_view sub_dir = TrZhEn(L"屏幕录制", L"Screen Recordings");
    std::filesystem::path dir;
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &raw_path)) &&
        raw_path != nullptr && raw_path[0] != L'\0') {
        dir = std::filesystem::path(raw_path) / sub_dir;
    }
    if (raw_path != nullptr) {
        ::CoTaskMemFree(raw_path);
        raw_path = nullptr;
    }
    if (dir.empty()) {
        dir = os::FileSystemUtils::ResolveDataRootDirectory() / L"Videos" / sub_dir;
    }
    return dir.wstring();
}

[[nodiscard]] std::wstring FormatClipboardLimitLabel(uint32_t max_items) {
    if (max_items == 0u) {
        return std::wstring(TrZhEn(L"无上限", L"Unlimited"));
    }
    return I18n::IsEnglish()
        ? std::format(L"{} items", max_items)
        : ZhUiStr(std::format(L"{} 条", max_items));
}

} // namespace

// ============================================================================
// SettingsRootWidget: Custom Fluent Navigation + Declarative Card Viewport
// ============================================================================

class SettingsDialogWindow::SettingsRootWidget final : public ui::Widget {
public:
    enum class RowKind : uint8_t {
        SectionHeader = 0,
        Segmented,
        Toggle,
        Disclosure,
        Dropdown,
        ActionPair,
        ColorButton,
        PowerTimeoutGrid,
        DefaultScanRoot,
        CustomScanRoot,
        ButtonStrip,
        TagChips,
        EmptyHint,
    };

    struct InlineActionBtn {
        std::wstring label;
        core::FluentIconGlyph icon = core::FluentIconGlyph::None;
        bool enabled = true;
        bool hidden = false;
        bool hide_when_detail_fits = false;
        bool danger = false;
        bool accent = false;
        bool text_link = false;
        bool dropdown_chevron = false;
        bool has_color_preview = false;
        ColorRgba preview_color{};
        float min_width_dip = 0.0f;
        std::function<void(const RectI& screen_rect)> on_click;
        RectF hit_rect_dip{}; // In content-scroll coordinates (y includes row.top_dip)
    };

    struct TimeoutGridCell {
        std::wstring group_label;
        std::wstring label;
        std::wstring value_label;
        core::FluentIconGlyph group_icon = core::FluentIconGlyph::None;
        std::function<void(const RectI& screen_rect)> on_click;
        RectF card_rect_dip{}; // In content-scroll coordinates
        RectF btn_rect_dip{};  // In content-scroll coordinates
    };

    struct SettingRow {
        RowKind kind = RowKind::Toggle;
        std::wstring title;
        std::wstring subtitle;
        std::wstring badge_text;
        float top_dip = 0.0f;
        float height_dip = kCardRowHeightDip;

        // Segmented options
        std::vector<std::wstring> segments;
        size_t active_segment = 0;
        std::function<void(size_t)> on_segment_selected;
        std::vector<RectF> segment_rects_dip;

        // Toggle state
        bool enabled = true;
        bool toggle_on = false;
        std::function<void(bool)> on_toggle;
        RectF toggle_rect_dip{};

        // Optional left Fluent checkbox (used for selectable update list items)
        bool checkable = false;
        bool checked = false;
        std::function<void(bool)> on_check;
        RectF checkbox_rect_dip{};
        bool is_child_row = false;

        // Power timeout matrix (with battery: headers + 2x2 dropdowns)
        std::vector<TimeoutGridCell> grid_cells;

        // Inline buttons / dropdowns / color pill buttons
        std::vector<InlineActionBtn> buttons;

        // Optional inline progress bar along bottom edge of card (negative = hidden, 0..1 = ratio)
        float progress_ratio = -1.0f;
        bool exclude_from_unified_width = false;
        bool stack_header_buttons = false;
        uint8_t alert_tone = 0;  // 0=Normal row, 1=Warning glyph, 2=Error glyph

        // Optional inline detail text rendered below the header band inside the same card row
        // (e.g. LiteShell update release notes: 3-line preview by default, expandable inline).
        std::wstring detail_text;
        bool detail_expanded = false;
        size_t detail_collapsed_lines = 3;
        size_t header_button_count = 0;
        float header_height_dip = 0.0f;
        float detail_text_top_dip = 0.0f;
        float detail_text_height_dip = 0.0f;
        std::wstring detail_display_text;
    };

    struct HitTarget {
        enum class Zone : uint8_t {
            None = 0,
            CloseButton,
            NavItem,
            RowSegment,
            RowToggle,
            RowCheckbox,
            RowButton,
            GridCellButton,
            ScrollbarThumb,
            ModalKeepConfigToggle,
            ModalCancelBtn,
            ModalConfirmBtn,
            ModalBackdrop,
            ColorPickerSvArea,
            ColorPickerHueBar,
            ColorPickerPreset,
            ActiveHoursWheel,
        };

        Zone zone = Zone::None;
        size_t primary_index = 0;
        size_t secondary_index = 0;

        bool operator==(const HitTarget&) const noexcept = default;
    };

    explicit SettingsRootWidget(SettingsDialogWindow* owner)
        : owner_(owner) {
        SetId("flyouts.settings_root");
        SetFocusable(true);
        InitColorPickerInputs();
    }

    void SetColorPickerInputsVisible(bool visible) {
        const std::array<ui::InlineEditBox*, 4> edits = {
            picker_hex_edit_.get(),
            picker_r_edit_.get(),
            picker_g_edit_.get(),
            picker_b_edit_.get(),
        };
        for (auto* edit : edits) {
            if (edit != nullptr) {
                edit->SetVisible(visible);
            }
        }
        if (!visible) {
            dragging_sv_ = false;
            dragging_hue_ = false;
        }
    }

    void OpenColorPickerModal(ColorPickerTarget target, ColorRgba initial_color) {
        if (owner_ == nullptr) {
            return;
        }
        owner_->color_picker_target_ = target;
        owner_->active_modal_ = OverlayModalKind::ColorPicker;

        picker_initial_color_ = ColorRgba{initial_color.r, initial_color.g, initial_color.b, 1.0f};
        picker_current_color_ = picker_initial_color_;
        const HsvColor hsv = RgbToHsv(picker_current_color_);
        picker_h_ = hsv.h;
        picker_s_ = hsv.s;
        picker_v_ = hsv.v;
        dragging_sv_ = false;
        dragging_hue_ = false;

        LayoutColorPickerInputs();
        SyncColorPickerInputs(nullptr);
        SetColorPickerInputsVisible(true);
        RequestFocus();
        Invalidate();
    }

    void ReleaseColorPickerGradientCaches() noexcept {
        picker_v_stops_.Reset();
        picker_hue_stops_.Reset();
    }

    void CloseActiveModal() {
        if (owner_ == nullptr) {
            return;
        }
        SetColorPickerInputsVisible(false);
        ReleaseColorPickerGradientCaches();
        ah_dragging_col_ = -1;
        ah_start_drag_offset_dip_ = 0.0f;
        ah_end_drag_offset_dip_ = 0.0f;
        ah_wheel_accum_ = 0.0f;
        owner_->active_modal_ = OverlayModalKind::None;
        RequestFocus();
        Invalidate();
    }

    void OpenActiveHoursPickerModal(int32_t start_hour, int32_t end_hour) {
        if (owner_ == nullptr) {
            return;
        }
        SetColorPickerInputsVisible(false);
        ReleaseColorPickerGradientCaches();
        ah_start_hour_ = ((start_hour % 24) + 24) % 24;
        ah_end_hour_ = ((end_hour % 24) + 24) % 24;
        ah_dragging_col_ = -1;
        ah_start_drag_offset_dip_ = 0.0f;
        ah_end_drag_offset_dip_ = 0.0f;
        ah_wheel_accum_ = 0.0f;
        ah_focused_col_ = 0;
        hovered_ = {};
        pressed_ = {};
        owner_->active_modal_ = OverlayModalKind::WuActiveHoursPicker;
        RequestFocus();
        Invalidate();
    }

    void CommitActiveHoursPickerModal() {
        if (owner_ == nullptr || !IsActiveHoursSpanValid()) {
            return;
        }
        const int32_t s = ah_start_hour_;
        const int32_t e = ah_end_hour_;
        CloseActiveModal();
        owner_->SetWindowsUpdateUxPrefAsync(L"active_hours", s, e);
    }

    void CommitColorPickerModal() {
        if (owner_ == nullptr) {
            return;
        }
        const ColorPickerTarget target = owner_->color_picker_target_;
        const ColorRgba chosen = picker_current_color_;
        SetColorPickerInputsVisible(false);
        ReleaseColorPickerGradientCaches();
        owner_->active_modal_ = OverlayModalKind::None;
        RequestFocus();
        owner_->ApplyColorPickerResult(target, chosen);
    }

    void ClearAllRows() noexcept {
        ReleaseColorPickerGradientCaches();
        rows_.clear();
        rows_.shrink_to_fit();
        content_height_dip_ = 0.0f;
        scroll_y_dip_ = 0.0f;
        hovered_ = {};
        pressed_ = {};
        dragging_sv_ = false;
        dragging_hue_ = false;
        scrollbar_.Reset();
        SetColorPickerInputsVisible(false);
    }

    void ResetScroll() noexcept {
        scroll_y_dip_ = 0.0f;
    }

    void ScrollToBottom() noexcept {
        scroll_y_dip_ = GetMaxScrollDip();
    }

    [[nodiscard]] bool IsRebuildingRows() const noexcept { return rebuilding_rows_; }

    void RebuildRows() {
        ScopedFlagGuard rebuild_guard(rebuilding_rows_);
        rows_.clear();
        content_height_dip_ = 0.0f;
        if (owner_ == nullptr || owner_->mode_ == DialogMode::StandaloneUninstall) {
            Invalidate();
            return;
        }

        const core::AppConfig app_cfg =
            (owner_->ctx_.configCenter != nullptr)
                ? owner_->ctx_.configCenter->GetConfig()
                : core::AppConfig{};
        const core::ThemeConfig theme_cfg =
            (owner_->ctx_.configCenter != nullptr)
                ? owner_->ctx_.configCenter->GetThemeConfig()
                : core::ThemeConfig{};

        switch (owner_->active_tab_) {
            case NavTab::Personalization:
                BuildPersonalizationTab(app_cfg, theme_cfg);
                break;
            case NavTab::TaskbarAndPanels:
                BuildTaskbarAndPanelsTab(app_cfg);
                break;
            case NavTab::Launcher:
                BuildLauncherTab(app_cfg);
                break;
            case NavTab::Display:
                BuildDisplayTab();
                break;
            case NavTab::Security:
                if (os::IsDefenderAvailable()) {
                    BuildSecurityTab();
                } else {
                    BuildSystemTab(app_cfg);
                }
                break;
            case NavTab::WindowsUpdate:
                BuildWindowsUpdateTab();
                break;
            case NavTab::System:
            default:
                BuildSystemTab(app_cfg);
                break;
        }

        LayoutRowCoordinates();
        ClampScroll();
        Invalidate();
    }

    void Arrange(const RectF& final_rect_dip) override {
        ui::Widget::Arrange(final_rect_dip);
        LayoutRowCoordinates();
        ClampScroll();
        LayoutColorPickerInputs();
    }

    [[nodiscard]] RectF GetCloseButtonRectLocal() const noexcept {
        const RectF b = GetLocalBounds();
        const float top = (kHeaderHeightDip - kCloseBtnHeightDip) * 0.5f;
        return RectF::FromXYWH(
            b.right - 8.0f - kCloseBtnWidthDip,
            top,
            kCloseBtnWidthDip,
            kCloseBtnHeightDip);
    }

    [[nodiscard]] bool IsHeaderDragPoint(PointF pt_dip) const noexcept {
        if (pt_dip.y < 0.0f || pt_dip.y >= kHeaderHeightDip) {
            return false;
        }
        return !GetCloseButtonRectLocal().Contains(pt_dip);
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        const RectF local = GetLocalBounds();
        const float op = ctx.accumulated_opacity;
        const float radius = owner_->corner_radius_dip_;

        // 1. Window base tint over DWM Blur / Acrylic backdrop
        ColorRgba win_tint{0.12f, 0.12f, 0.14f, 0.92f};
        bool is_dark = true;
        if (owner_->ctx_.themeManager != nullptr) {
            const auto theme = owner_->ctx_.themeManager->GetResolvedTheme();
            is_dark = theme.is_dark_mode;
            win_tint = core::ThemeManager::ResolveWindowSurfaceTint(
                theme,
                core::ShellSurfaceKind::Flyout,
                owner_->backdrop_active_,
                true);
        }
        win_tint.a *= op;
        if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(win_tint)) {
            // DWM DWMWCP_ROUND clips outer window corners; FillRectangle avoids spending 1 curve primitive
            ctx.dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()), bg_br);
        }

        if (owner_->mode_ == DialogMode::StandaloneUninstall) {
            PaintHeaderBar(
                ctx,
                local,
                TrZhEn(L"卸载 LiteShell", L"Uninstall LiteShell"),
                core::FluentIconGlyph::Delete);
            const RectF body_rc{18.0f, kHeaderHeightDip + 2.0f, local.Width() - 18.0f, local.Height() - 14.0f};
            PaintUninstallCardBody(ctx, body_rc, is_dark);
        } else {
            PaintHeaderBar(
                ctx,
                local,
                TrZhEn(L"LiteShell 设置", L"LiteShell Settings"),
                core::FluentIconGlyph::Settings);
            PaintNavigationSidebar(ctx, local, is_dark);
            PaintContentViewport(ctx, local, is_dark);

            if (owner_->active_modal_ != OverlayModalKind::None) {
                PaintModalOverlay(ctx, local, is_dark);
            }
        }

        PaintInlineToast(ctx, local, is_dark);

        // Outer 1px subtle window frame border (sole DrawRoundedRectangle in window)
        ColorRgba border_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
        border_col.a *= op;
        if (auto* border_br = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            const float stroke_r = (std::max)(0.0f, radius - 0.5f);
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(0.5f, 0.5f, local.Width() - 0.5f, local.Height() - 0.5f),
                    stroke_r,
                    stroke_r),
                border_br,
                1.0f);
        }
    }

    void OnMouseMove(ui::MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }

        if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker && ah_dragging_col_ >= 0) {
            constexpr float kWheelItemH = 28.0f;
            float dy = event.local_pos_dip.y - ah_drag_start_y_;
            if (std::abs(event.local_pos_dip.y - ah_drag_origin_y_) > 4.0f) {
                ah_drag_moved_ = true;
            }
            while (dy <= -kWheelItemH) {
                StepActiveHour(ah_dragging_col_, 1);
                ah_drag_start_y_ -= kWheelItemH;
                dy += kWheelItemH;
                ah_drag_moved_ = true;
            }
            while (dy >= kWheelItemH) {
                StepActiveHour(ah_dragging_col_, -1);
                ah_drag_start_y_ += kWheelItemH;
                dy -= kWheelItemH;
                ah_drag_moved_ = true;
            }
            if (ah_dragging_col_ == 0) {
                ah_start_drag_offset_dip_ = dy;
            } else {
                ah_end_drag_offset_dip_ = dy;
            }
            Invalidate();
            event.handled = true;
            return;
        }

        if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
            if (dragging_sv_) {
                UpdateColorPickerFromSvPoint(event.local_pos_dip);
                event.handled = true;
                return;
            }
            if (dragging_hue_) {
                UpdateColorPickerFromHuePoint(event.local_pos_dip);
                event.handled = true;
                return;
            }
        }

        const RectF vp = GetContentViewportRect();
        const RectF sb_track = GetScrollbarTrackRect(vp);
        bool sb_changed = false;
        if (owner_->active_modal_ == OverlayModalKind::None &&
            scrollbar_.HandleMouseMove(
                sb_track, content_height_dip_, vp.Height(), event.local_pos_dip, scroll_y_dip_, &sb_changed, 28.0f)) {
            if (sb_changed) {
                ClampScroll();
                Invalidate();
            }
            event.handled = true;
            return;
        }

        const bool sb_hov_changed =
            (owner_->active_modal_ == OverlayModalKind::None) &&
            scrollbar_.UpdateHover(HasScrollbar(), sb_track, event.local_pos_dip);
        const HitTarget hit = HitTestAt(event.local_pos_dip);
        if (hit != hovered_ || sb_hov_changed) {
            hovered_ = hit;
            SetCursor(IsInteractiveZone(hit.zone) ? ui::CursorType::Hand : ui::CursorType::Arrow);
            Invalidate();
        }
        event.handled = true;
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        if (hovered_.zone != HitTarget::Zone::None || scrollbar_.hovered) {
            hovered_ = {};
            scrollbar_.hovered = false;
            Invalidate();
        }
        event.handled = true;
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (event.button != ui::MouseButton::Left || owner_ == nullptr) {
            return;
        }

        RequestFocus();

        if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
            const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(GetLocalBounds());
            for (int col = 0; col < 2; ++col) {
                if (ahl.wheel_rects[col].Contains(event.local_pos_dip)) {
                    ah_focused_col_ = col;
                    ah_dragging_col_ = col;
                    ah_drag_start_y_ = event.local_pos_dip.y;
                    ah_drag_origin_y_ = event.local_pos_dip.y;
                    ah_drag_moved_ = false;
                    ah_start_drag_offset_dip_ = 0.0f;
                    ah_end_drag_offset_dip_ = 0.0f;
                    pressed_ = {};
                    CaptureMouse();
                    Invalidate();
                    event.handled = true;
                    return;
                }
            }
        }

        if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
            const ColorPickerLayout cp = ComputeColorPickerLayout(GetLocalBounds());
            const RectF sv_hit = cp.sv_rect.Inflate(4.0f, 4.0f);
            const RectF hue_hit = cp.hue_rect.Inflate(4.0f, 6.0f);
            if (sv_hit.Contains(event.local_pos_dip)) {
                dragging_sv_ = true;
                dragging_hue_ = false;
                pressed_ = {};
                CaptureMouse();
                UpdateColorPickerFromSvPoint(event.local_pos_dip);
                event.handled = true;
                return;
            }
            if (hue_hit.Contains(event.local_pos_dip)) {
                dragging_hue_ = true;
                dragging_sv_ = false;
                pressed_ = {};
                CaptureMouse();
                UpdateColorPickerFromHuePoint(event.local_pos_dip);
                event.handled = true;
                return;
            }
        }

        if (owner_->inline_toast_kind_ != InlineToastKind::None &&
            !inline_toast_rc_dip_.IsEmpty() &&
            inline_toast_rc_dip_.Contains(event.local_pos_dip)) {
            owner_->DismissInlineToast();
            event.handled = true;
            return;
        }

        if (owner_->active_modal_ == OverlayModalKind::None) {
            const RectF vp = GetContentViewportRect();
            const RectF sb_track = GetScrollbarTrackRect(vp);
            if (HasScrollbar() &&
                scrollbar_.HandleMouseDown(
                    sb_track, content_height_dip_, vp.Height(), event.local_pos_dip, scroll_y_dip_, 28.0f)) {
                ClampScroll();
                pressed_ = {};
                CaptureMouse();
                Invalidate();
                event.handled = true;
                return;
            }
        }

        const HitTarget hit = HitTestAt(event.local_pos_dip);
        if (hit.zone != HitTarget::Zone::None) {
            pressed_ = hit;
            CaptureMouse();
            Invalidate();
            event.handled = true;
        }
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (event.button != ui::MouseButton::Left || owner_ == nullptr) {
            return;
        }

        if (ah_dragging_col_ >= 0) {
            const int col = ah_dragging_col_;
            const bool moved = ah_drag_moved_;
            ah_dragging_col_ = -1;
            ah_start_drag_offset_dip_ = 0.0f;
            ah_end_drag_offset_dip_ = 0.0f;
            ReleaseMouseCapture();
            if (!moved && owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
                const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(GetLocalBounds());
                const RectF& wrc = ahl.wheel_rects[col];
                if (wrc.Contains(event.local_pos_dip)) {
                    constexpr float kWheelItemH = 28.0f;
                    const float center_y = wrc.Center().y;
                    const int slot = std::clamp(
                        static_cast<int>(std::lround((event.local_pos_dip.y - center_y) / kWheelItemH)),
                        -2,
                        2);
                    if (slot != 0) {
                        StepActiveHour(col, slot);
                    }
                }
            }
            hovered_ = HitTestAt(event.local_pos_dip);
            Invalidate();
            event.handled = true;
            return;
        }

        if (dragging_sv_ || dragging_hue_) {
            dragging_sv_ = false;
            dragging_hue_ = false;
            ReleaseMouseCapture();
            hovered_ = HitTestAt(event.local_pos_dip);
            Invalidate();
            event.handled = true;
            return;
        }

        const RectF vp = GetContentViewportRect();
        if (scrollbar_.HandleMouseUp(HasScrollbar(), GetScrollbarTrackRect(vp), event.local_pos_dip)) {
            ReleaseMouseCapture();
            Invalidate();
            event.handled = true;
            return;
        }

        const HitTarget down_hit = pressed_;
        pressed_ = {};
        ReleaseMouseCapture();

        const HitTarget up_hit = HitTestAt(event.local_pos_dip);
        hovered_ = up_hit;
        Invalidate();

        if (down_hit.zone != HitTarget::Zone::None && down_hit == up_hit) {
            ActivateHitTarget(up_hit);
            event.handled = true;
        }
    }

    void OnMouseCaptureLost() override {
        scrollbar_.dragging = false;
        dragging_sv_ = false;
        dragging_hue_ = false;
        ah_dragging_col_ = -1;
        ah_start_drag_offset_dip_ = 0.0f;
        ah_end_drag_offset_dip_ = 0.0f;
        pressed_ = {};
        Invalidate();
    }

    void OnMouseWheel(ui::MouseEvent& event) override {
        if (owner_ == nullptr || owner_->mode_ == DialogMode::StandaloneUninstall ||
            event.is_horizontal_wheel) {
            return;
        }
        if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
            const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(GetLocalBounds());
            int target_col = ah_focused_col_;
            if (ahl.wheel_rects[0].Contains(event.local_pos_dip)) {
                target_col = 0;
            } else if (ahl.wheel_rects[1].Contains(event.local_pos_dip)) {
                target_col = 1;
            }
            ah_focused_col_ = target_col;
            // Wheel down (negative delta) rolls the drum upward to the next hour (+1).
            ah_wheel_accum_ += -event.wheel_delta;
            int steps = 0;
            while (ah_wheel_accum_ >= 0.5f) {
                ++steps;
                ah_wheel_accum_ -= 1.0f;
            }
            while (ah_wheel_accum_ <= -0.5f) {
                --steps;
                ah_wheel_accum_ += 1.0f;
            }
            if (steps != 0) {
                StepActiveHour(target_col, steps);
                Invalidate();
            }
            event.handled = true;
            return;
        }
        if (owner_->active_modal_ != OverlayModalKind::None) {
            return;
        }
        if (GetMaxScrollDip() <= 0.5f) {
            return;
        }
        UINT wheel_lines = 3;
        (void)::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &wheel_lines, 0);
        const float step_dip = (wheel_lines == WHEEL_PAGESCROLL)
            ? (std::max)(120.0f, GetContentViewportRect().Height() * 0.85f)
            : static_cast<float>(std::clamp<UINT>(wheel_lines, 1u, 12u)) * 32.0f;
        scroll_y_dip_ -= event.wheel_delta * step_dip;
        ClampScroll();
        hovered_ = HitTestAt(event.local_pos_dip);
        Invalidate();
        event.handled = true;
    }

    void OnKeyDown(ui::KeyEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        if (owner_->mode_ == DialogMode::FullSettings &&
            owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
            if (event.virtual_key == VK_UP) {
                StepActiveHour(ah_focused_col_, -1);
                Invalidate();
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_DOWN) {
                StepActiveHour(ah_focused_col_, 1);
                Invalidate();
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT || event.virtual_key == VK_TAB) {
                ah_focused_col_ = (ah_focused_col_ == 0) ? 1 : 0;
                Invalidate();
                event.handled = true;
                return;
            }
            if (event.virtual_key == VK_RETURN) {
                if (IsActiveHoursSpanValid()) {
                    CommitActiveHoursPickerModal();
                }
                event.handled = true;
                return;
            }
        }
        if (event.virtual_key == VK_RETURN &&
            owner_->mode_ == DialogMode::FullSettings &&
            owner_->active_modal_ == OverlayModalKind::ColorPicker) {
            CommitColorPickerModal();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_ESCAPE) {
            if (owner_->mode_ == DialogMode::FullSettings &&
                owner_->active_modal_ != OverlayModalKind::None) {
                if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
                    owner_->RevertPendingResolutionChange();
                } else {
                    CloseActiveModal();
                }
            } else {
                owner_->RequestCloseWithUnsavedCheck();
            }
            event.handled = true;
        }
    }

private:
    struct ColorPickerLayout {
        RectF card_rc{};
        RectF title_rc{};
        RectF preview_rc{};
        RectF sv_rect{};
        RectF hue_rect{};
        RectF hex_label_rc{};
        RectF r_label_rc{};
        RectF g_label_rc{};
        RectF b_label_rc{};
        RectF hex_edit_rc{};
        RectF r_edit_rc{};
        RectF g_edit_rc{};
        RectF b_edit_rc{};
        std::array<RectF, kColorPickerPresetCount> preset_rects{};
        RectF cancel_btn_rc{};
        RectF apply_btn_rc{};
    };

    [[nodiscard]] ColorPickerLayout ComputeColorPickerLayout(const RectF& local) const noexcept {
        ColorPickerLayout out{};
        const float card_w = (std::min)(380.0f, (std::max)(310.0f, local.Width() - 32.0f));
        const float card_h = (std::min)(386.0f, (std::max)(326.0f, local.Height() - 28.0f));
        out.card_rc = RectF::FromXYWH(
            std::round((local.Width() - card_w) * 0.5f),
            std::round((local.Height() - card_h) * 0.5f),
            card_w,
            card_h);

        const float pad_x = 18.0f;
        const float ix = out.card_rc.left + pad_x;
        const float ir = out.card_rc.right - pad_x;
        const float iw = (std::max)(120.0f, ir - ix);

        // Header
        out.preview_rc = RectF::FromXYWH(ir - 44.0f, out.card_rc.top + 15.0f, 44.0f, 24.0f);
        out.title_rc = RectF::FromXYWH(ix, out.card_rc.top + 14.0f, (std::max)(60.0f, iw - 54.0f), 26.0f);

        // SV square height adapts gracefully if window is compact
        const float sv_h = std::clamp(card_h - 234.0f, 92.0f, 152.0f);
        const float sv_y = out.card_rc.top + 50.0f;
        out.sv_rect = RectF::FromXYWH(ix, sv_y, iw, sv_h);

        // Hue spectrum bar
        const float hue_y = out.sv_rect.bottom + 12.0f;
        out.hue_rect = RectF::FromXYWH(ix, hue_y, iw, 14.0f);

        // Input row (HEX | R | G | B)
        const float lbl_y = out.hue_rect.bottom + 12.0f;
        const float lbl_h = 15.0f;
        const float edit_y = lbl_y + lbl_h + 3.0f;
        const float edit_h = 30.0f;
        const float col_gap = 8.0f;
        const float avail_cols = (std::max)(160.0f, iw - col_gap * 3.0f);
        const float rgb_w = std::floor(avail_cols * 0.21f);
        const float hex_w = (std::max)(84.0f, avail_cols - rgb_w * 3.0f);

        float cx = ix;
        out.hex_label_rc = RectF::FromXYWH(cx, lbl_y, hex_w, lbl_h);
        out.hex_edit_rc = RectF::FromXYWH(cx, edit_y, hex_w, edit_h);
        cx += hex_w + col_gap;

        out.r_label_rc = RectF::FromXYWH(cx, lbl_y, rgb_w, lbl_h);
        out.r_edit_rc = RectF::FromXYWH(cx, edit_y, rgb_w, edit_h);
        cx += rgb_w + col_gap;

        out.g_label_rc = RectF::FromXYWH(cx, lbl_y, rgb_w, lbl_h);
        out.g_edit_rc = RectF::FromXYWH(cx, edit_y, rgb_w, edit_h);
        cx += rgb_w + col_gap;

        out.b_label_rc = RectF::FromXYWH(cx, lbl_y, rgb_w, lbl_h);
        out.b_edit_rc = RectF::FromXYWH(cx, edit_y, rgb_w, edit_h);

        // Compact 8-preset strip
        const float preset_size = 24.0f;
        const float preset_y = out.hex_edit_rc.bottom + 14.0f;
        const float preset_gap = (kColorPickerPresetCount > 1)
            ? (std::max)(6.0f, (iw - preset_size * static_cast<float>(kColorPickerPresetCount)) /
                                   static_cast<float>(kColorPickerPresetCount - 1))
            : 0.0f;
        for (size_t i = 0; i < kColorPickerPresetCount; ++i) {
            const float px = ix + static_cast<float>(i) * (preset_size + preset_gap);
            out.preset_rects[i] = RectF::FromXYWH(px, preset_y, preset_size, preset_size);
        }

        // Footer buttons
        const float btn_h = 32.0f;
        const float btn_y = out.card_rc.bottom - 14.0f - btn_h;
        const float apply_w = 104.0f;
        const float cancel_w = 88.0f;
        out.apply_btn_rc = RectF::FromXYWH(ir - apply_w, btn_y, apply_w, btn_h);
        out.cancel_btn_rc = RectF::FromXYWH(out.apply_btn_rc.left - 10.0f - cancel_w, btn_y, cancel_w, btn_h);
        return out;
    }

    void InitColorPickerInputs() {
        auto configure_edit = [this](
                                  const char* id,
                                  size_t max_len,
                                  DWRITE_TEXT_ALIGNMENT align) -> std::shared_ptr<ui::InlineEditBox> {
            auto box = std::make_shared<ui::InlineEditBox>();
            box->SetId(id);
            box->SetMaxLength(max_len);
            box->SetTextFormatRole(core::TextFormatRole::Monospace);
            box->SetTextAlignment(align);
            box->SetFillOnlyBorder(true);
            box->SetCancelOnFocusLost(false);
            box->SetCommitOnFocusLost(true);
            box->SetVisible(false);
            box->SetOnCancel([this](ui::InlineEditBox*) {
                CloseActiveModal();
            });
            AddChild(box);
            return box;
        };

        picker_hex_edit_ = configure_edit(
            "flyouts.settings_color_hex", 7, DWRITE_TEXT_ALIGNMENT_LEADING);
        picker_r_edit_ = configure_edit(
            "flyouts.settings_color_r", 3, DWRITE_TEXT_ALIGNMENT_CENTER);
        picker_g_edit_ = configure_edit(
            "flyouts.settings_color_g", 3, DWRITE_TEXT_ALIGNMENT_CENTER);
        picker_b_edit_ = configure_edit(
            "flyouts.settings_color_b", 3, DWRITE_TEXT_ALIGNMENT_CENTER);

        picker_hex_edit_->SetOnTextChanged([this](ui::InlineEditBox* sender, const std::wstring& text) {
            if (syncing_picker_inputs_) {
                return;
            }
            if (const auto parsed = ParseHexColorW(text); parsed.has_value()) {
                ApplyRgbFromPickerInput(*parsed, sender);
            }
        });
        picker_hex_edit_->SetOnCommit([this](ui::InlineEditBox* sender, const std::wstring& text) {
            if (syncing_picker_inputs_) {
                return;
            }
            if (const auto parsed = ParseHexColorW(text); parsed.has_value()) {
                ApplyRgbFromPickerInput(*parsed, nullptr);
            } else {
                SyncColorPickerInputs(nullptr);
            }
            if (sender != nullptr && sender->IsFocused()) {
                CommitColorPickerModal();
            }
        });

        auto bind_rgb_channel = [this](ui::InlineEditBox* box, int channel_idx) {
            box->SetOnTextChanged([this, channel_idx](ui::InlineEditBox* sender, const std::wstring& text) {
                if (syncing_picker_inputs_) {
                    return;
                }
                const auto ch = ParseByteChannelW(text);
                if (!ch.has_value()) {
                    return;
                }
                uint8_t r = FloatChannelToByte(picker_current_color_.r);
                uint8_t g = FloatChannelToByte(picker_current_color_.g);
                uint8_t b = FloatChannelToByte(picker_current_color_.b);
                if (channel_idx == 0) r = *ch;
                else if (channel_idx == 1) g = *ch;
                else b = *ch;
                ApplyRgbFromPickerInput(ColorRgba::FromBytes(r, g, b, 255), sender);
            });
            box->SetOnCommit([this, channel_idx](ui::InlineEditBox* sender, const std::wstring& text) {
                if (syncing_picker_inputs_) {
                    return;
                }
                if (const auto ch = ParseByteChannelW(text); ch.has_value()) {
                    uint8_t r = FloatChannelToByte(picker_current_color_.r);
                    uint8_t g = FloatChannelToByte(picker_current_color_.g);
                    uint8_t b = FloatChannelToByte(picker_current_color_.b);
                    if (channel_idx == 0) r = *ch;
                    else if (channel_idx == 1) g = *ch;
                    else b = *ch;
                    ApplyRgbFromPickerInput(ColorRgba::FromBytes(r, g, b, 255), nullptr);
                } else {
                    SyncColorPickerInputs(nullptr);
                }
                if (sender != nullptr && sender->IsFocused()) {
                    CommitColorPickerModal();
                }
            });
        };

        bind_rgb_channel(picker_r_edit_.get(), 0);
        bind_rgb_channel(picker_g_edit_.get(), 1);
        bind_rgb_channel(picker_b_edit_.get(), 2);
    }

    void LayoutColorPickerInputs() {
        const RectF local = GetLocalBounds();
        if (local.IsEmpty()) {
            return;
        }
        const ColorPickerLayout cp = ComputeColorPickerLayout(local);
        if (picker_hex_edit_) picker_hex_edit_->SetBounds(cp.hex_edit_rc);
        if (picker_r_edit_) picker_r_edit_->SetBounds(cp.r_edit_rc);
        if (picker_g_edit_) picker_g_edit_->SetBounds(cp.g_edit_rc);
        if (picker_b_edit_) picker_b_edit_->SetBounds(cp.b_edit_rc);
    }

    void SyncColorPickerInputs(const ui::InlineEditBox* skip_box) {
        ScopedFlagGuard sync_guard(syncing_picker_inputs_);
        const uint8_t r = FloatChannelToByte(picker_current_color_.r);
        const uint8_t g = FloatChannelToByte(picker_current_color_.g);
        const uint8_t b = FloatChannelToByte(picker_current_color_.b);

        if (picker_hex_edit_ && picker_hex_edit_.get() != skip_box) {
            picker_hex_edit_->SetText(FormatColorHexW(picker_current_color_), false);
        }
        if (picker_r_edit_ && picker_r_edit_.get() != skip_box) {
            picker_r_edit_->SetText(std::to_wstring(r), false);
        }
        if (picker_g_edit_ && picker_g_edit_.get() != skip_box) {
            picker_g_edit_->SetText(std::to_wstring(g), false);
        }
        if (picker_b_edit_ && picker_b_edit_.get() != skip_box) {
            picker_b_edit_->SetText(std::to_wstring(b), false);
        }
    }

    void ApplyRgbFromPickerInput(ColorRgba color, const ui::InlineEditBox* skip_box) {
        picker_current_color_ = ColorRgba{color.r, color.g, color.b, 1.0f};
        const HsvColor hsv = RgbToHsv(picker_current_color_);
        if (hsv.s > 1e-4f) {
            picker_h_ = hsv.h;
        }
        picker_s_ = hsv.s;
        picker_v_ = hsv.v;
        SyncColorPickerInputs(skip_box);
        Invalidate();
    }

    void UpdateColorPickerFromSvPoint(PointF pt_dip) {
        const ColorPickerLayout cp = ComputeColorPickerLayout(GetLocalBounds());
        if (cp.sv_rect.Width() <= 1.0f || cp.sv_rect.Height() <= 1.0f) {
            return;
        }
        picker_s_ = std::clamp((pt_dip.x - cp.sv_rect.left) / cp.sv_rect.Width(), 0.0f, 1.0f);
        picker_v_ = std::clamp(1.0f - (pt_dip.y - cp.sv_rect.top) / cp.sv_rect.Height(), 0.0f, 1.0f);
        picker_current_color_ = HsvToRgb(picker_h_, picker_s_, picker_v_);
        SyncColorPickerInputs(nullptr);
        Invalidate();
    }

    void UpdateColorPickerFromHuePoint(PointF pt_dip) {
        const ColorPickerLayout cp = ComputeColorPickerLayout(GetLocalBounds());
        if (cp.hue_rect.Width() <= 1.0f) {
            return;
        }
        const float t = std::clamp((pt_dip.x - cp.hue_rect.left) / cp.hue_rect.Width(), 0.0f, 1.0f);
        picker_h_ = t * 359.99f;
        picker_current_color_ = HsvToRgb(picker_h_, picker_s_, picker_v_);
        SyncColorPickerInputs(nullptr);
        Invalidate();
    }

    [[nodiscard]] static bool IsInteractiveZone(HitTarget::Zone z) noexcept {
        return z != HitTarget::Zone::None && z != HitTarget::Zone::ModalBackdrop;
    }

    [[nodiscard]] float GetSidebarWidthDip() const noexcept {
        return sidebar_width_dip_;
    }

    [[nodiscard]] RectF GetContentViewportRect() const noexcept {
        const RectF b = GetLocalBounds();
        const float sidebar_w = GetSidebarWidthDip();
        return RectF{
            sidebar_w,
            kHeaderHeightDip,
            (std::max)(sidebar_w + 1.0f, b.right - 2.0f),
            (std::max)(kHeaderHeightDip + 1.0f, b.bottom - 2.0f),
        };
    }

    [[nodiscard]] float GetMaxScrollDip() const noexcept {
        const RectF vp = GetContentViewportRect();
        return (std::max)(0.0f, content_height_dip_ - vp.Height());
    }

    void ClampScroll() noexcept {
        scroll_y_dip_ = std::clamp(scroll_y_dip_, 0.0f, GetMaxScrollDip());
    }

    [[nodiscard]] bool HasScrollbar() const noexcept {
        return GetMaxScrollDip() > 1.0f;
    }

    [[nodiscard]] RectF GetScrollbarTrackRect(const RectF& vp) const noexcept {
        return ui::InlineVerticalScrollbar::MakeRightTrackRect(vp.right, vp.top + 6.0f, vp.bottom - 6.0f);
    }

    [[nodiscard]] RectF GetScrollbarThumbRect(const RectF& track) const noexcept {
        if (content_height_dip_ <= 1.0f || track.IsEmpty()) {
            return {};
        }
        const RectF vp = GetContentViewportRect();
        const float ratio = std::clamp(vp.Height() / content_height_dip_, 0.08f, 1.0f);
        const float thumb_h = (std::max)(28.0f, track.Height() * ratio);
        const float max_sc = GetMaxScrollDip();
        const float t = (max_sc > 0.5f) ? std::clamp(scroll_y_dip_ / max_sc, 0.0f, 1.0f) : 0.0f;
        const float top = track.top + (track.Height() - thumb_h) * t;
        return RectF{track.left, top, track.right, top + thumb_h};
    }

    [[nodiscard]] RectF GetNavItemRect(size_t nav_idx) const noexcept {
        const float y = kHeaderHeightDip + 8.0f +
                        static_cast<float>(nav_idx) * (kNavRowHeightDip + kNavRowGapDip);
        return RectF::FromXYWH(
            kNavHorzInsetDip,
            y,
            GetSidebarWidthDip() - kNavHorzInsetDip * 2.0f,
            kNavRowHeightDip);
    }

    struct ActiveHoursPickerLayout {
        RectF card_rc{};
        RectF title_rc{};
        std::array<RectF, 2> col_label_rects{};
        std::array<RectF, 2> wheel_rects{};
        RectF dash_rc{};
        RectF status_rc{};
        RectF cancel_btn_rc{};
        RectF confirm_btn_rc{};
    };

    [[nodiscard]] int32_t GetActiveHoursSpan() const noexcept {
        return (ah_end_hour_ - ah_start_hour_ + 24) % 24;
    }

    [[nodiscard]] bool IsActiveHoursSpanValid() const noexcept {
        const int32_t span = GetActiveHoursSpan();
        return span >= 1 && span <= 18;
    }

    void StepActiveHour(int col, int delta) noexcept {
        if (col == 0) {
            ah_start_hour_ = (((ah_start_hour_ + delta) % 24) + 24) % 24;
        } else {
            ah_end_hour_ = (((ah_end_hour_ + delta) % 24) + 24) % 24;
        }
    }

    [[nodiscard]] ActiveHoursPickerLayout ComputeActiveHoursPickerLayout(const RectF& local) const noexcept {
        ActiveHoursPickerLayout out{};
        const float card_w = (std::min)(304.0f, (std::max)(268.0f, local.Width() - 32.0f));
        const float card_h = 286.0f;
        out.card_rc = RectF::FromXYWH(
            std::round((local.Width() - card_w) * 0.5f),
            std::round((local.Height() - card_h) * 0.5f),
            card_w,
            card_h);

        const float pad_x = 20.0f;
        const float ix = out.card_rc.left + pad_x;
        const float ir = out.card_rc.right - pad_x;
        const float iw = (std::max)(120.0f, ir - ix);

        out.title_rc = RectF::FromXYWH(ix, out.card_rc.top + 14.0f, iw, 24.0f);

        const float dash_w = 20.0f;
        const float col_w = std::floor((iw - dash_w) * 0.5f);
        const float col0_x = ix;
        const float col1_x = ix + col_w + dash_w;

        out.col_label_rects[0] = RectF::FromXYWH(col0_x, out.card_rc.top + 44.0f, col_w, 16.0f);
        out.col_label_rects[1] = RectF::FromXYWH(col1_x, out.card_rc.top + 44.0f, col_w, 16.0f);

        const float wheel_y = out.card_rc.top + 64.0f;
        const float wheel_h = 140.0f; // 5 visible slots * 28 DIP
        out.wheel_rects[0] = RectF::FromXYWH(col0_x, wheel_y, col_w, wheel_h);
        out.wheel_rects[1] = RectF::FromXYWH(col1_x, wheel_y, col_w, wheel_h);
        out.dash_rc = RectF::FromXYWH(col0_x + col_w, wheel_y, dash_w, wheel_h);

        out.status_rc = RectF::FromXYWH(ix, wheel_y + wheel_h + 8.0f, iw, 18.0f);

        const float btn_h = 32.0f;
        const float btn_y = out.card_rc.bottom - 16.0f - btn_h;
        const float confirm_w = 92.0f;
        const float cancel_w = 80.0f;
        out.confirm_btn_rc = RectF::FromXYWH(ir - confirm_w, btn_y, confirm_w, btn_h);
        out.cancel_btn_rc = RectF::FromXYWH(out.confirm_btn_rc.left - 10.0f - cancel_w, btn_y, cancel_w, btn_h);
        return out;
    }

    [[nodiscard]] RectF GetModalCardRect(const RectF& local) const noexcept {
        if (owner_ && owner_->active_modal_ == OverlayModalKind::ColorPicker) {
            return ComputeColorPickerLayout(local).card_rc;
        }
        if (owner_ && owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
            return ComputeActiveHoursPickerLayout(local).card_rc;
        }
        const float w = (std::min)(416.0f, local.Width() - 32.0f);
        float h = 168.0f;
        if (owner_) {
            if (owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
                h = 196.0f;
            } else if (owner_->active_modal_ == OverlayModalKind::UpdateDeployConfirm ||
                       owner_->active_modal_ == OverlayModalKind::WuUninstallConfirm ||
                       owner_->active_modal_ == OverlayModalKind::WuRebootConfirm ||
                       owner_->active_modal_ == OverlayModalKind::WuShutdownConfirm) {
                h = 184.0f;
            }
        }
        return RectF::FromXYWH(
            (local.Width() - w) * 0.5f,
            (local.Height() - h) * 0.5f,
            w,
            h);
    }

    struct SimpleConfirmLayout {
        RectF cancel_btn_rc{};
        RectF confirm_btn_rc{};
    };

    [[nodiscard]] static SimpleConfirmLayout ComputeSimpleConfirmLayout(const RectF& body_rc) noexcept {
        SimpleConfirmLayout out{};
        const float btn_h = 32.0f;
        const float btn_w = 118.0f;
        const float btn_y = body_rc.bottom - btn_h;
        out.confirm_btn_rc = RectF::FromXYWH(body_rc.right - btn_w, btn_y, btn_w, btn_h);
        out.cancel_btn_rc = RectF::FromXYWH(
            out.confirm_btn_rc.left - 10.0f - 96.0f, btn_y, 96.0f, btn_h);
        return out;
    }

    struct UninstallBodyLayout {
        RectF toggle_row_rc{};
        RectF toggle_pill_rc{};
        RectF cancel_btn_rc{};
        RectF confirm_btn_rc{};
    };

    [[nodiscard]] static UninstallBodyLayout ComputeUninstallBodyLayout(const RectF& body_rc) noexcept {
        UninstallBodyLayout out{};
        const float btn_h = 32.0f;
        const float btn_w = 118.0f;
        const float btn_y = body_rc.bottom - btn_h;
        out.confirm_btn_rc = RectF::FromXYWH(body_rc.right - btn_w, btn_y, btn_w, btn_h);
        out.cancel_btn_rc = RectF::FromXYWH(
            out.confirm_btn_rc.left - 10.0f - 88.0f, btn_y, 88.0f, btn_h);

        const float tog_h = 38.0f;
        const float tog_y = btn_y - 12.0f - tog_h;
        out.toggle_row_rc = RectF::FromXYWH(body_rc.left, tog_y, body_rc.Width(), tog_h);
        out.toggle_pill_rc = RectF::FromXYWH(
            out.toggle_row_rc.right - 48.0f,
            out.toggle_row_rc.Center().y - 10.0f,
            40.0f,
            20.0f);
        return out;
    }

    [[nodiscard]] RectI LocalDipToScreenPx(const RectF& local_rc_dip) const noexcept {
        if (owner_ == nullptr || !owner_->IsValid()) {
            return {};
        }
        const uint32_t dpi = owner_->GetDpi();
        POINT tl{DipToPhysical(local_rc_dip.left, dpi), DipToPhysical(local_rc_dip.top, dpi)};
        POINT br{DipToPhysical(local_rc_dip.right, dpi), DipToPhysical(local_rc_dip.bottom, dpi)};
        ::ClientToScreen(owner_->GetHwnd(), &tl);
        ::ClientToScreen(owner_->GetHwnd(), &br);
        return RectI{tl.x, tl.y, br.x, br.y};
    }

    // ------------------------------------------------------------------------
    // Tab Builders
    // ------------------------------------------------------------------------

    void AddSectionHeader(
        std::wstring title,
        std::vector<InlineActionBtn> header_actions = {},
        std::wstring subtitle = {},
        bool stack_actions_below = false) {
        SettingRow hdr{};
        hdr.kind = RowKind::SectionHeader;
        hdr.title = std::move(title);
        hdr.subtitle = std::move(subtitle);
        hdr.height_dip = hdr.subtitle.empty() ? kSectionHeaderHeightDip : 54.0f;
        hdr.buttons = std::move(header_actions);
        hdr.stack_header_buttons = stack_actions_below;
        rows_.push_back(std::move(hdr));
    }

    void BuildPersonalizationTab(
        const core::AppConfig& app_cfg,
        const core::ThemeConfig& theme_cfg) {
        // Group 1: Theme & appearance
        AddSectionHeader(std::wstring(TrZhEn(L"外观与主题", L"Theme & appearance")));

        // 1. Color Mode (Light / Dark)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"颜色模式", L"Color mode"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"浅色", L"Light")),
                std::wstring(TrZhEn(L"深色", L"Dark")),
            };
            bool is_dark_now = true;
            if (owner_ && owner_->ctx_.themeManager != nullptr) {
                is_dark_now = owner_->ctx_.themeManager->GetResolvedTheme().is_dark_mode;
            } else {
                const auto mode_enum = theme_cfg.mode.GetColorModeEnum();
                is_dark_now = (mode_enum == core::ThemeColorMode::Light)
                    ? false
                    : ((mode_enum == core::ThemeColorMode::Dark)
                           ? true
                           : SettingsDialogWindow::QuerySystemAppsDarkMode());
            }
            r.active_segment = is_dark_now ? 1 : 0;
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                const bool want_dark = (idx == 1);
                (void)SettingsDialogWindow::SetSystemAppsAndShellDarkMode(want_dark);
                auto th = owner_->ctx_.configCenter->GetThemeConfig();
                th.mode.color_mode = want_dark ? "dark" : "light";
                (void)owner_->ctx_.configCenter->SaveThemeConfig(th, true);
            };
            rows_.push_back(std::move(r));
        }

        // 2. Window Material (Glass Blur / Win11)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"窗口材质", L"Window material"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"毛玻璃", L"Glass blur")),
                L"Win11",
            };
            r.active_segment =
                (theme_cfg.materials.GetStyleEnum() == core::ShellMaterialStyle::Win11) ? 1 : 0;
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto th = owner_->ctx_.configCenter->GetThemeConfig();
                th.materials.style = (idx == 1) ? "win11" : "blur";
                (void)owner_->ctx_.configCenter->SaveThemeConfig(th, true);
            };
            rows_.push_back(std::move(r));
        }

        // 3. Transparency Effects
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"透明效果", L"Transparency effects"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = core::ThemeManager::QuerySystemTransparencyEnabled();
            r.on_toggle = [this](bool on) {
                (void)SettingsDialogWindow::SetSystemTransparencyEnabled(on);
                if (owner_ && owner_->ctx_.themeManager) {
                    (void)owner_->ctx_.themeManager->RefreshTheme(true);
                }
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // 4. Accent Color (sleek color preview pill + in-app Fluent Color Picker modal)
        {
            const ColorRgba active_accent = (owner_ && owner_->ctx_.themeManager != nullptr)
                ? owner_->ctx_.themeManager->GetResolvedTheme().accent_base
                : theme_cfg.mode.custom_accent_color;

            SettingRow r{};
            r.kind = RowKind::ColorButton;
            r.title = std::wstring(TrZhEn(L"主题色", L"Accent color"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn color_btn{};
            color_btn.label = FormatColorHexW(active_accent);
            color_btn.has_color_preview = true;
            color_btn.preview_color = active_accent;
            color_btn.on_click = [this, active_accent](const RectI&) {
                OpenColorPickerModal(ColorPickerTarget::AccentColor, active_accent);
            };
            r.buttons.push_back(std::move(color_btn));
            rows_.push_back(std::move(r));
        }

        // 5. Accent on title bars & borders
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(
                L"标题栏与窗口边框着色",
                L"Accent on title bars & borders"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = core::ThemeManager::QuerySystemColorPrevalence();
            r.on_toggle = [this](bool next) {
                (void)core::ThemeManager::ApplySystemColorPrevalence(next);
                if (owner_ && owner_->ctx_.themeManager) {
                    (void)owner_->ctx_.themeManager->RefreshTheme(true);
                }
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        // Group 2: Desktop background
        AddSectionHeader(std::wstring(TrZhEn(L"桌面背景", L"Desktop background")));

        const core::WallpaperMode wp_mode = theme_cfg.wallpaper.GetModeEnum();

        // Background Type (Image / Solid — always preserves OS wallpaper path!)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"背景类型", L"Background type"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"图片", L"Picture")),
                std::wstring(TrZhEn(L"纯色", L"Solid color")),
            };
            r.active_segment = (wp_mode == core::WallpaperMode::Solid) ? 1 : 0;
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto updated = owner_->ctx_.configCenter->GetThemeConfig();
                if (idx == 1) {
                    if (updated.wallpaper.wallpaper_landscape.empty()) {
                        const std::wstring sys_wp = core::ThemeManager::QuerySystemDesktopWallpaperPath();
                        if (!sys_wp.empty()) {
                            updated.wallpaper.wallpaper_landscape = sys_wp;
                        }
                    }
                    updated.wallpaper.mode = "solid";
                    (void)core::ThemeManager::ApplySystemSolidColorWallpaper(
                        updated.wallpaper.fallback_solid_color);
                } else {
                    updated.wallpaper.mode = "image";
                    (void)core::ThemeManager::ApplySystemWallpaperFitStyle(
                        updated.wallpaper.GetFitModeEnum());
                    if (!updated.wallpaper.wallpaper_landscape.empty()) {
                        SettingsDialogWindow::SetSystemDesktopWallpaper(
                            updated.wallpaper.wallpaper_landscape);
                    }
                }
                (void)owner_->ctx_.configCenter->SaveThemeConfig(updated, true);
                if (owner_->ctx_.themeManager) {
                    (void)owner_->ctx_.themeManager->RefreshTheme(true);
                }
                RebuildRows();
            };
            rows_.push_back(std::move(r));
        }

        if (wp_mode == core::WallpaperMode::Image) {
            {
                std::wstring effective_landscape = theme_cfg.wallpaper.wallpaper_landscape;
                if (effective_landscape.empty() && owner_ && owner_->ctx_.themeManager != nullptr) {
                    effective_landscape = owner_->ctx_.themeManager->GetResolvedTheme().landscape_wallpaper_path;
                }

                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.title = std::wstring(TrZhEn(L"横屏壁纸", L"Landscape wallpaper"));
                r.subtitle = effective_landscape.empty()
                    ? std::wstring(TrZhEn(L"未指定图片，点击浏览选择桌面壁纸", L"No image selected, click Browse to choose one"))
                    : effective_landscape;
                r.height_dip = kCardRowTallHeightDip;

                InlineActionBtn browse_btn{};
                browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
                browse_btn.icon = core::FluentIconGlyph::FolderOpen;
                browse_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseWallpaperPath(false);
                };
                r.buttons.push_back(std::move(browse_btn));
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.title = std::wstring(TrZhEn(L"竖屏壁纸", L"Portrait wallpaper"));
                r.subtitle = theme_cfg.wallpaper.wallpaper_portrait.empty()
                    ? std::wstring(TrZhEn(L"未单独设置（自动居中裁剪横屏壁纸）", L"Auto center-crops landscape wallpaper"))
                    : theme_cfg.wallpaper.wallpaper_portrait;
                r.height_dip = kCardRowTallHeightDip;

                InlineActionBtn browse_btn{};
                browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
                browse_btn.icon = core::FluentIconGlyph::FolderOpen;
                browse_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseWallpaperPath(true);
                };
                r.buttons.push_back(std::move(browse_btn));
                rows_.push_back(std::move(r));
            }

            {
                const core::WallpaperFitMode cur_fit = theme_cfg.wallpaper.GetFitModeEnum();
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"填充方式", L"Wallpaper fit"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = std::wstring(FormatWallpaperFitLabel(cur_fit)) + L"  \u25BE";
                combo.on_click = [this, cur_fit](const RectI& anchor_px) {
                    ShowWallpaperFitDropdownMenu(cur_fit, anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }
        } else {
            const ColorRgba active_solid = theme_cfg.wallpaper.fallback_solid_color;
            SettingRow r{};
            r.kind = RowKind::ColorButton;
            r.title = std::wstring(TrZhEn(L"背景纯色", L"Background color"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn color_btn{};
            color_btn.label = FormatColorHexW(active_solid);
            color_btn.has_color_preview = true;
            color_btn.preview_color = active_solid;
            color_btn.on_click = [this, active_solid](const RectI&) {
                OpenColorPickerModal(ColorPickerTarget::SolidWallpaper, active_solid);
            };
            r.buttons.push_back(std::move(color_btn));
            rows_.push_back(std::move(r));
        }

        // Group 3: Desktop icons
        AddSectionHeader(std::wstring(TrZhEn(L"桌面图标", L"Desktop icons")));

        auto add_desktop_icon_toggle = [&](std::wstring label, bool current_val, auto mutator) {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::move(label);
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = current_val;
            r.on_toggle = [this, mutator](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                mutator(cfg.desktop, on);
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        };

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopThisPc)),
            app_cfg.desktop.show_this_pc,
            [](core::DesktopConfig& d, bool v) { d.show_this_pc = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopRecycleBin)),
            app_cfg.desktop.show_recycle_bin,
            [](core::DesktopConfig& d, bool v) { d.show_recycle_bin = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopControlPanel)),
            app_cfg.desktop.show_control_panel,
            [](core::DesktopConfig& d, bool v) { d.show_control_panel = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopUserFolder)),
            app_cfg.desktop.show_user_folder,
            [](core::DesktopConfig& d, bool v) { d.show_user_folder = v; });

        add_desktop_icon_toggle(
            std::wstring(Tr(StringId::DesktopNetwork)),
            app_cfg.desktop.show_network,
            [](core::DesktopConfig& d, bool v) { d.show_network = v; });

        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"快捷方式角标", L"Shortcut arrow overlay"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = theme_cfg.wallpaper.show_shortcut_arrow;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto th = owner_->ctx_.configCenter->GetThemeConfig();
                th.wallpaper.show_shortcut_arrow = on;
                (void)owner_->ctx_.configCenter->SaveThemeConfig(th, true);
            };
            rows_.push_back(std::move(r));
        }
    }

    void BuildTaskbarAndPanelsTab(const core::AppConfig& app_cfg) {
        // Group 1: Taskbar
        AddSectionHeader(std::wstring(TrZhEn(L"任务栏", L"Taskbar")));

        // 1. Taskbar alignment (Left / Center)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"图标对齐", L"Icon alignment"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"靠左", L"Left")),
                std::wstring(TrZhEn(L"居中", L"Center")),
            };
            r.active_segment = (app_cfg.taskbar.alignment == "left") ? 0 : 1;
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.taskbar.alignment = (idx == 0) ? "left" : "center";
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // 2. Taskbar visibility (Always / Half-hidden / Auto-hide)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"显示模式", L"Visibility mode"));
            r.subtitle = std::wstring(TrZhEn(
                L"半隐藏保留 24 DIP 触控热区",
                L"Half-hide keeps a 24 DIP touch strip"));
            r.height_dip = kCardRowTallHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"始终显示", L"Always")),
                std::wstring(TrZhEn(L"自动半隐藏", L"Half-hide")),
                std::wstring(TrZhEn(L"自动隐藏", L"Auto-hide")),
            };
            const auto vis_mode = app_cfg.taskbar.GetVisibilityModeEnum();
            r.active_segment = (vis_mode == events::TaskbarVisibilityMode::HalfHidden)
                ? 1
                : ((vis_mode == events::TaskbarVisibilityMode::AutoHide) ? 2 : 0);
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.taskbar.visibility_mode = (idx == 1)
                    ? "half_hidden"
                    : ((idx == 2) ? "auto_hide" : "always_visible");
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // 3. Secondary monitor taskbar
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"副屏显示任务栏", L"Show taskbar on secondary monitors"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = app_cfg.taskbar.show_on_secondary_monitors;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.taskbar.show_on_secondary_monitors = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // 4. Taskbar touch keyboard icon policy (auto / always / never)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"触摸键盘图标", L"Touch keyboard icon"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"无键盘时", L"No keyboard")),
                std::wstring(TrZhEn(L"始终", L"Always")),
                std::wstring(TrZhEn(L"从不", L"Never")),
            };
            const auto& tk_mode = app_cfg.taskbar.touch_keyboard_icon;
            r.active_segment = (tk_mode == "always") ? 1u : ((tk_mode == "never") ? 2u : 0u);
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.taskbar.touch_keyboard_icon = (idx == 1u)
                    ? "always"
                    : ((idx == 2u) ? "never" : "auto");
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // Group 2: Start & Quick Settings
        AddSectionHeader(std::wstring(TrZhEn(L"开始菜单与快捷设置", L"Start & Quick Settings")));

        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"快捷设置布局风格", L"Quick Settings layout"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {
                std::wstring(TrZhEn(L"现代卡片", L"Modern Bento")),
                std::wstring(TrZhEn(L"Win11 经典", L"Win11 Grid")),
            };
            r.active_segment =
                (app_cfg.flyouts.GetQuickSettingsStyleEnum() == core::QuickSettingsLayoutStyle::Win11) ? 1 : 0;
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.flyouts.quick_settings_style = (idx == 1) ? "win11" : "bento";
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"隐藏用户头像", L"Hide user avatar"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = app_cfg.start_menu.hide_user_avatar;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.start_menu.hide_user_avatar = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"隐藏用户名", L"Hide user name"));
            r.height_dip = kCardRowCompactHeightDip;
            r.toggle_on = app_cfg.start_menu.hide_user_name;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.start_menu.hide_user_name = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // Group 3: Notifications
        {
            std::vector<InlineActionBtn> notif_hdr_btns;
            if (!app_cfg.flyouts.notification_muted_apps.empty()) {
                InlineActionBtn clear_btn{};
                clear_btn.label = std::wstring(TrZhEn(L"清空屏蔽", L"Clear all"));
                clear_btn.on_click = [this](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.flyouts.notification_muted_apps.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                notif_hdr_btns.push_back(std::move(clear_btn));
            }
            AddSectionHeader(
                std::wstring(TrZhEn(L"通知", L"Notifications")),
                std::move(notif_hdr_btns));

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"通知提示音", L"Notification sound"));
                r.subtitle = std::wstring(TrZhEn(
                    L"弹出通知时播放 Windows 系统提示音（遵循系统声音方案与静音标记）",
                    L"Play Windows notification sound on popups (respects sound scheme & silent flag)"));
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = app_cfg.flyouts.notification_sound_enabled;
                r.on_toggle = [this](bool on) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.flyouts.notification_sound_enabled = on;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"勿扰模式", L"Do not disturb"));
                r.subtitle = std::wstring(TrZhEn(
                    L"隐藏通知弹窗与提示音，通知静默收纳到通知中心",
                    L"Suppress toast banners & sounds; archive silently in Notification Center"));
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = app_cfg.flyouts.notification_do_not_disturb;
                r.on_toggle = [this](bool on) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.flyouts.notification_do_not_disturb = on;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::TagChips;
                r.title = std::wstring(TrZhEn(L"已屏蔽应用", L"Blocked apps"));
                r.subtitle = std::wstring(TrZhEn(
                    L"暂无已屏蔽应用（鼠标悬停通知卡片右上角可一键屏蔽）",
                    L"No blocked apps (hover a notification card and click the block icon)"));
                r.height_dip = kCardRowTallHeightDip;
                for (const auto& muted_utf8 : app_cfg.flyouts.notification_muted_apps) {
                    if (muted_utf8.empty()) {
                        continue;
                    }
                    InlineActionBtn chip{};
                    chip.label = os::FileSystemUtils::Utf8ToWide(muted_utf8);
                    chip.icon = core::FluentIconGlyph::Cancel;
                    chip.on_click = [this, muted_utf8](const RectI&) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        auto& list = cfg.flyouts.notification_muted_apps;
                        list.erase(
                            std::remove(list.begin(), list.end(), muted_utf8),
                            list.end());
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                        RebuildRows();
                    };
                    r.buttons.push_back(std::move(chip));
                }
                rows_.push_back(std::move(r));
            }
        }

        // Group 4: Context Menu Extensions (Autoruns-style non-destructive manager)
        {
            std::vector<InlineActionBtn> ext_hdr_btns;
            if (app_cfg.file_manager.enable_third_party_context_menu &&
                !app_cfg.file_manager.blocked_context_menu_clsids.empty()) {
                InlineActionBtn enable_all_btn{};
                enable_all_btn.label = std::wstring(TrZhEn(L"全部启用", L"Enable all"));
                enable_all_btn.on_click = [this](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.file_manager.blocked_context_menu_clsids.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                ext_hdr_btns.push_back(std::move(enable_all_btn));
            }
            {
                InlineActionBtn rescan_btn{};
                rescan_btn.label = std::wstring(TrZhEn(L"重新扫描", L"Rescan"));
                rescan_btn.icon = core::FluentIconGlyph::Refresh;
                rescan_btn.on_click = [this](const RectI&) {
                    shell_view::ShellContextExtensionManager::Instance().RefreshCatalog();
                    RebuildRows();
                };
                ext_hdr_btns.push_back(std::move(rescan_btn));
            }
            AddSectionHeader(
                std::wstring(TrZhEn(L"右键菜单扩展", L"Context menu extensions")),
                std::move(ext_hdr_btns));

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"启用第三方右键扩展", L"Enable third-party context menu extensions"));
                r.subtitle = std::wstring(TrZhEn(
                    L"自动识别静态、现代与 COM 扩展（仅在 LiteShell 内生效）",
                    L"Auto-detect static, modern & COM handlers (LiteShell only)"));
                r.height_dip = kCardRowTallHeightDip;
                r.toggle_on = app_cfg.file_manager.enable_third_party_context_menu;
                r.on_toggle = [this](bool on) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.file_manager.enable_third_party_context_menu = on;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            if (app_cfg.file_manager.enable_third_party_context_menu) {
                const auto extensions =
                    shell_view::ShellContextExtensionManager::Instance().GetCatalogSnapshot(false);
                if (extensions.empty()) {
                    SettingRow r{};
                    r.kind = RowKind::EmptyHint;
                    r.title = std::wstring(TrZhEn(
                        L"未检测到第三方右键扩展",
                        L"No third-party context menu extensions detected"));
                    r.height_dip = kCardRowHeightDip;
                    rows_.push_back(std::move(r));
                } else {
                    for (const auto& ext : extensions) {
                        SettingRow r{};
                        r.kind = RowKind::Toggle;
                        r.title = ext.display_name;
                        r.subtitle = ext.source_detail;
                        r.height_dip = kCardRowTallHeightDip;
                        r.toggle_on = !shell_view::ShellContextExtensionManager::IsExtensionBlocked(
                            app_cfg.file_manager.blocked_context_menu_clsids, ext.id);
                        r.on_toggle = [this, ext_id = ext.id](bool on) {
                            if (!owner_ || !owner_->ctx_.configCenter) return;
                            auto cfg = owner_->ctx_.configCenter->GetConfig();
                            shell_view::ShellContextExtensionManager::SetExtensionBlocked(
                                cfg.file_manager.blocked_context_menu_clsids, ext_id, !on);
                            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                            RebuildRows();
                        };
                        rows_.push_back(std::move(r));
                    }
                }
            }
        }
    }

    void BuildLauncherTab(const core::AppConfig& app_cfg) {
        const auto defaults = core::QueryDefaultLauncherScanSources();
        const auto effective_roots = core::ResolveEffectiveLauncherScanRoots(app_cfg.launcher_plugin);
        const bool is_default_state = core::AreLauncherScanRootsDefault(app_cfg.launcher_plugin);

        std::vector<InlineActionBtn> hdr_btns;
        if (!is_default_state) {
            InlineActionBtn restore_btn{};
            restore_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Restore defaults"));
            restore_btn.icon = core::FluentIconGlyph::History;
            restore_btn.on_click = [this](const RectI&) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.launcher_plugin.scan_roots_customized = false;
                cfg.launcher_plugin.scan_roots.clear();
                cfg.launcher_plugin.custom_roots.clear();
                cfg.launcher_plugin.custom_paths.clear();
                cfg.launcher_plugin.disabled_default_sources.clear();
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            hdr_btns.push_back(std::move(restore_btn));
        }
        {
            InlineActionBtn add_btn{};
            add_btn.label = std::wstring(TrZhEn(L"添加目录", L"Add folder"));
            add_btn.icon = core::FluentIconGlyph::Add;
            add_btn.accent = true;
            add_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseAndAddCustomScanFolder();
            };
            hdr_btns.push_back(std::move(add_btn));
        }

        AddSectionHeader(
            std::wstring(TrZhEn(L"搜索索引目录", L"Search index folders")),
            std::move(hdr_btns),
            std::wstring(TrZhEn(
                L"配置 Win+S 启动器扫描的应用目录与递归深度（支持 .lnk 与 .exe）",
                L"Configure folders and recursion depth indexed by Win+S launcher (.lnk & .exe)")));

        if (effective_roots.empty()) {
            SettingRow empty_r{};
            empty_r.kind = RowKind::EmptyHint;
            empty_r.title = std::wstring(TrZhEn(
                L"当前没有索引目录，点击右上角“添加目录”或“恢复默认”开始扫描",
                L"No index folders configured. Click 'Add folder' or 'Restore defaults' above."));
            empty_r.height_dip = 48.0f;
            rows_.push_back(std::move(empty_r));
        } else {
            for (size_t i = 0; i < effective_roots.size(); ++i) {
                const auto& root = effective_roots[i];
                SettingRow r{};
                r.kind = RowKind::CustomScanRoot;
                r.title = ResolveScanRootDisplayTitle(root.path, defaults);
                r.subtitle = root.path;
                r.height_dip = 56.0f;

                InlineActionBtn depth_btn{};
                depth_btn.label = I18n::IsEnglish()
                    ? std::format(L"Depth {} \u25BE", root.max_depth)
                    : ZhUiStr(std::format(L"深度 {} 层 \u25BE", root.max_depth));
                const int32_t cur_depth = root.max_depth;
                depth_btn.on_click = [this, i, cur_depth](const RectI& anchor_px) {
                    ShowDepthDropdownMenu(i, cur_depth, anchor_px);
                };
                r.buttons.push_back(std::move(depth_btn));

                InlineActionBtn del_btn{};
                del_btn.icon = core::FluentIconGlyph::Delete;
                del_btn.danger = true;
                del_btn.on_click = [this, i](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    auto roots = core::ResolveEffectiveLauncherScanRoots(cfg.launcher_plugin);
                    if (i < roots.size()) {
                        roots.erase(roots.begin() + static_cast<ptrdiff_t>(i));
                        cfg.launcher_plugin.scan_roots_customized = true;
                        cfg.launcher_plugin.scan_roots = std::move(roots);
                        cfg.launcher_plugin.custom_roots.clear();
                        cfg.launcher_plugin.custom_paths.clear();
                        cfg.launcher_plugin.disabled_default_sources.clear();
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    }
                };
                r.buttons.push_back(std::move(del_btn));

                rows_.push_back(std::move(r));
            }
        }

        // --- Clipboard History (Win+V) Component ---
        AddSectionHeader(
            std::wstring(TrZhEn(L"剪贴板历史 (Win+V)", L"Clipboard history (Win+V)")));

        {
            SettingRow clip_enable_row{};
            clip_enable_row.kind = RowKind::Toggle;
            clip_enable_row.title = std::wstring(TrZhEn(
                L"启用剪贴板历史",
                L"Enable clipboard history"));
            clip_enable_row.height_dip = kCardRowCompactHeightDip;
            clip_enable_row.toggle_on = app_cfg.clipboard_plugin.enabled;
            clip_enable_row.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.clipboard_plugin.enabled = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            rows_.push_back(std::move(clip_enable_row));
        }

        {
            const bool clip_on = app_cfg.clipboard_plugin.enabled;
            const uint32_t cur_limit = app_cfg.clipboard_plugin.max_history_items;
            SettingRow clip_limit_row{};
            clip_limit_row.kind = RowKind::Dropdown;
            clip_limit_row.title = std::wstring(TrZhEn(
                L"历史记录上限",
                L"History limit"));
            clip_limit_row.subtitle = std::wstring(TrZhEn(
                L"仅限未固定项，重启后自动清空",
                L"Unpinned items only; cleared on restart"));
            clip_limit_row.height_dip = kCardRowTallHeightDip;
            clip_limit_row.enabled = clip_on;

            InlineActionBtn combo{};
            combo.label = FormatClipboardLimitLabel(cur_limit);
            combo.dropdown_chevron = true;
            combo.enabled = clip_on;
            combo.on_click = [this, cur_limit](const RectI& anchor_px) {
                ShowClipboardLimitDropdownMenu(cur_limit, anchor_px);
            };
            clip_limit_row.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(clip_limit_row));
        }

        // --- Screen Snip (Win+Shift+S / PrtSc) Component ---
        AddSectionHeader(
            std::wstring(TrZhEn(L"截图 (Win+Shift+S / PrtSc)", L"Screenshots (Win+Shift+S / PrtSc)")));

        {
            SettingRow snip_auto_row{};
            snip_auto_row.kind = RowKind::Toggle;
            snip_auto_row.title = std::wstring(TrZhEn(
                L"自动保存到本地",
                L"Auto-save screenshots"));
            snip_auto_row.height_dip = kCardRowCompactHeightDip;
            snip_auto_row.toggle_on = app_cfg.screen_capture_plugin.snip_auto_save;
            snip_auto_row.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.snip_auto_save = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            rows_.push_back(std::move(snip_auto_row));
        }

        {
            const bool auto_save_on = app_cfg.screen_capture_plugin.snip_auto_save;
            const std::wstring& custom_snip_dir = app_cfg.screen_capture_plugin.snip_save_dir;
            SettingRow snip_dir_row{};
            snip_dir_row.kind = RowKind::ActionPair;
            snip_dir_row.title = std::wstring(TrZhEn(
                L"保存目录",
                L"Save folder"));
            snip_dir_row.subtitle = custom_snip_dir.empty()
                ? QueryDefaultScreenshotsDirDisplay()
                : custom_snip_dir;
            snip_dir_row.height_dip = kCardRowTallHeightDip;
            snip_dir_row.enabled = auto_save_on;

            if (!custom_snip_dir.empty()) {
                InlineActionBtn reset_btn{};
                reset_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Default"));
                reset_btn.icon = core::FluentIconGlyph::History;
                reset_btn.enabled = auto_save_on;
                reset_btn.on_click = [this](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.snip_save_dir.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                snip_dir_row.buttons.push_back(std::move(reset_btn));
            }

            InlineActionBtn browse_btn{};
            browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
            browse_btn.icon = core::FluentIconGlyph::FolderOpen;
            browse_btn.enabled = auto_save_on;
            browse_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseScreenCaptureSaveDir(false);
            };
            snip_dir_row.buttons.push_back(std::move(browse_btn));
            rows_.push_back(std::move(snip_dir_row));
        }

        // --- Screen Recording (Win+Shift+R) Component ---
        AddSectionHeader(
            std::wstring(TrZhEn(L"屏幕录制 (Win+Shift+R)", L"Screen recording (Win+Shift+R)")));

        {
            const std::wstring& custom_rec_dir = app_cfg.screen_capture_plugin.record_save_dir;
            SettingRow rec_dir_row{};
            rec_dir_row.kind = RowKind::ActionPair;
            rec_dir_row.title = std::wstring(TrZhEn(
                L"保存目录",
                L"Save folder"));
            rec_dir_row.subtitle = custom_rec_dir.empty()
                ? QueryDefaultScreenRecordingsDirDisplay()
                : custom_rec_dir;
            rec_dir_row.height_dip = kCardRowTallHeightDip;

            if (!custom_rec_dir.empty()) {
                InlineActionBtn reset_btn{};
                reset_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Default"));
                reset_btn.icon = core::FluentIconGlyph::History;
                reset_btn.on_click = [this](const RectI&) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_save_dir.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    RebuildRows();
                };
                rec_dir_row.buttons.push_back(std::move(reset_btn));
            }

            InlineActionBtn browse_btn{};
            browse_btn.label = std::wstring(TrZhEn(L"浏览", L"Browse"));
            browse_btn.icon = core::FluentIconGlyph::FolderOpen;
            browse_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseScreenCaptureSaveDir(true);
            };
            rec_dir_row.buttons.push_back(std::move(browse_btn));
            rows_.push_back(std::move(rec_dir_row));
        }

        const bool gpus_loading =
            (owner_ != nullptr && owner_->recording_gpus_loading_ && !owner_->recording_gpus_loaded_);
        if (owner_ != nullptr && !owner_->recording_gpus_loaded_ && !owner_->recording_gpus_loading_) {
            owner_->RefreshRecordingGpusAsync();
        }

        const bool is_hw_encoder =
            (app_cfg.screen_capture_plugin.record_encoder_mode != "software");
        const bool has_hw_gpus =
            (owner_ != nullptr && !owner_->recording_gpu_adapters_.empty());
        const bool sw_hevc_supported =
            (owner_ != nullptr && owner_->recording_sw_hevc_supported_);
        const std::string& cur_gpu_id = app_cfg.screen_capture_plugin.record_gpu_id;
        const std::string& cur_codec = app_cfg.screen_capture_plugin.record_codec;

        const os::GpuAdapterOption* selected_gpu = nullptr;
        if (owner_ != nullptr && !cur_gpu_id.empty()) {
            for (const auto& gpu : owner_->recording_gpu_adapters_) {
                if (gpu.id == cur_gpu_id) {
                    selected_gpu = &gpu;
                    break;
                }
            }
        }

        {
            SettingRow fps_row{};
            fps_row.kind = RowKind::Segmented;
            fps_row.title = std::wstring(TrZhEn(L"帧率", L"Frame rate"));
            fps_row.height_dip = kCardRowCompactHeightDip;
            if (is_hw_encoder) {
                fps_row.segments = {L"30 fps", L"60 fps", L"120 fps"};
                const uint32_t cur_fps = app_cfg.screen_capture_plugin.record_fps;
                fps_row.active_segment =
                    (cur_fps <= 45u) ? 0u : ((cur_fps <= 90u) ? 1u : 2u);
                fps_row.on_segment_selected = [this](size_t idx) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_fps =
                        (idx == 0u) ? 30u : ((idx == 2u) ? 120u : 60u);
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                };
            } else {
                fps_row.segments = {L"30 fps", L"60 fps"};
                fps_row.active_segment =
                    (app_cfg.screen_capture_plugin.record_fps <= 45u) ? 0u : 1u;
                fps_row.on_segment_selected = [this](size_t idx) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_fps = (idx == 0u) ? 30u : 60u;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                };
            }
            rows_.push_back(std::move(fps_row));
        }

        {
            SettingRow quality_row{};
            quality_row.kind = RowKind::Segmented;
            quality_row.title = std::wstring(TrZhEn(L"画质", L"Video quality"));
            quality_row.height_dip = kCardRowCompactHeightDip;
            quality_row.segments = {
                std::wstring(TrZhEn(L"标准", L"Standard")),
                std::wstring(TrZhEn(L"高", L"High")),
                std::wstring(TrZhEn(L"原画", L"Original")),
            };
            const std::string& cur_q = app_cfg.screen_capture_plugin.record_quality;
            quality_row.active_segment =
                (cur_q == "standard") ? 0u : ((cur_q == "high") ? 1u : 2u);
            quality_row.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.record_quality =
                    (idx == 0u) ? "standard" : ((idx == 1u) ? "high" : "original");
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(quality_row));
        }

        {
            SettingRow enc_row{};
            enc_row.kind = RowKind::Segmented;
            enc_row.title = std::wstring(TrZhEn(L"编码方式", L"Encoder"));
            enc_row.subtitle = is_hw_encoder
                ? std::wstring(TrZhEn(
                      L"使用显卡编码，占用更低",
                      L"Uses GPU encoding for lower CPU usage"))
                : std::wstring(TrZhEn(
                      L"使用处理器编码，兼容性更好",
                      L"Uses CPU encoding for broader compatibility"));
            enc_row.height_dip = kCardRowTallHeightDip;
            enc_row.segments = {
                std::wstring(TrZhEn(L"硬件编码", L"Hardware")),
                std::wstring(TrZhEn(L"软件编码", L"Software")),
            };
            enc_row.active_segment = is_hw_encoder ? 0u : 1u;
            enc_row.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.record_encoder_mode =
                    (idx == 0u) ? "hardware" : "software";
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(enc_row));
        }

        {
            SettingRow gpu_row{};
            gpu_row.kind = RowKind::Dropdown;
            gpu_row.title = std::wstring(TrZhEn(L"编码显卡", L"Encoding GPU"));
            gpu_row.height_dip = kCardRowTallHeightDip;
            const bool gpu_selectable = is_hw_encoder && has_hw_gpus;
            gpu_row.enabled = gpu_selectable;

            std::wstring gpu_label;
            if (cur_gpu_id.empty()) {
                gpu_label = std::wstring(TrZhEn(L"自动", L"Auto"));
            } else if (selected_gpu != nullptr) {
                gpu_label = os::FormatGpuAdapterDisplayLabel(*selected_gpu);
            } else {
                gpu_label = std::wstring(TrZhEn(L"已断开（自动）", L"Unavailable (Auto)"));
            }

            if (!is_hw_encoder) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"仅在硬件编码时生效",
                    L"Only used with hardware encoding"));
            } else if (gpus_loading) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"正在检测可用显卡...",
                    L"Detecting available GPUs..."));
            } else if (selected_gpu != nullptr) {
                const std::wstring codecs = os::FormatGpuAdapterCodecsSummary(*selected_gpu);
                if (!codecs.empty()) {
                    gpu_row.subtitle =
                        std::wstring(TrZhEn(L"支持 ", L"Supports ")) + codecs;
                } else {
                    gpu_row.subtitle = std::wstring(TrZhEn(
                        L"该显卡不支持硬件编码",
                        L"Hardware encoding unavailable on this GPU"));
                }
            } else if (!cur_gpu_id.empty()) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"原显卡已断开，将自动选择",
                    L"Saved GPU unavailable; using Auto"));
            } else if (has_hw_gpus) {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"自动使用录制屏幕所在显卡",
                    L"Uses the GPU driving the recorded display"));
            } else {
                gpu_row.subtitle = std::wstring(TrZhEn(
                    L"未检测到可用显卡，将改用软件编码",
                    L"No compatible GPU found; will use software"));
            }

            InlineActionBtn combo{};
            combo.label = std::move(gpu_label);
            combo.dropdown_chevron = true;
            combo.enabled = gpu_selectable;
            combo.on_click = [this, cur_gpu_id](const RectI& anchor_px) {
                ShowRecordingGpuDropdownMenu(cur_gpu_id, anchor_px);
            };
            gpu_row.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(gpu_row));
        }

        {
            SettingRow codec_row{};
            codec_row.kind = RowKind::Segmented;
            codec_row.title = std::wstring(TrZhEn(L"编码格式", L"Video codec"));
            codec_row.height_dip = kCardRowTallHeightDip;

            if (!is_hw_encoder) {
                if (sw_hevc_supported) {
                    codec_row.segments = {L"H.264", L"H.265"};
                    const bool is_hevc = (cur_codec == "hevc");
                    codec_row.active_segment = is_hevc ? 1u : 0u;
                    codec_row.subtitle = is_hevc
                        ? std::wstring(TrZhEn(
                              L"压缩率更高，文件更小",
                              L"Smaller files at similar quality"))
                        : std::wstring(TrZhEn(
                              L"兼容性最佳，适合大多数播放器",
                              L"Best compatibility across players"));
                    codec_row.on_segment_selected = [this](size_t idx) {
                        if (!owner_ || !owner_->ctx_.configCenter) return;
                        auto cfg = owner_->ctx_.configCenter->GetConfig();
                        cfg.screen_capture_plugin.record_codec =
                            (idx == 1u) ? "hevc" : "h264";
                        (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                    };
                } else {
                    codec_row.segments = {L"H.264"};
                    codec_row.active_segment = 0u;
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"兼容性最佳，适合大多数播放器",
                        L"Best compatibility across players"));
                }
            } else {
                codec_row.segments = {L"H.264", L"H.265", L"AV1"};
                codec_row.active_segment =
                    (cur_codec == "av1") ? 2u : ((cur_codec == "hevc") ? 1u : 0u);

                auto check_gpu_codec = [&](const os::GpuAdapterOption& g) noexcept {
                    if (cur_codec == "av1") return g.supports_hw_av1;
                    if (cur_codec == "hevc") return g.supports_hw_hevc;
                    return g.supports_hw_h264;
                };
                bool hw_supported = false;
                if (selected_gpu != nullptr) {
                    hw_supported = check_gpu_codec(*selected_gpu);
                } else if (owner_ != nullptr) {
                    bool checked_attached = false;
                    for (const auto& g : owner_->recording_gpu_adapters_) {
                        if (g.attached_outputs > 0u) {
                            checked_attached = true;
                            if (check_gpu_codec(g)) {
                                hw_supported = true;
                                break;
                            }
                        }
                    }
                    if (!checked_attached) {
                        for (const auto& g : owner_->recording_gpu_adapters_) {
                            if (check_gpu_codec(g)) {
                                hw_supported = true;
                                break;
                            }
                        }
                    }
                }

                if (!hw_supported && has_hw_gpus) {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"当前显卡不支持该格式，录制时将改用 H.264",
                        L"Not supported on this GPU; will use H.264"));
                } else if (cur_codec == "av1") {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"压缩率最高，适合高画质与高帧率",
                        L"Highest efficiency for high quality and FPS"));
                } else if (cur_codec == "hevc") {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"画质与体积均衡，文件更小",
                        L"Balanced quality with smaller files"));
                } else {
                    codec_row.subtitle = std::wstring(TrZhEn(
                        L"兼容性最佳，适合大多数播放器",
                        L"Best compatibility across players"));
                }

                codec_row.on_segment_selected = [this](size_t idx) {
                    if (!owner_ || !owner_->ctx_.configCenter) return;
                    auto cfg = owner_->ctx_.configCenter->GetConfig();
                    cfg.screen_capture_plugin.record_codec =
                        (idx == 2u) ? "av1" : ((idx == 1u) ? "hevc" : "h264");
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                };
            }
            rows_.push_back(std::move(codec_row));
        }

        // --- Screen Capture / Text Extraction (OCR) Component ---
        auto& ocr_mgr = os::OcrModelManager::Instance();
        const bool runtime_ok = ocr_mgr.IsRuntimeAvailable();
        const bool models_installed = ocr_mgr.AreModelsInstalled();
        const os::OcrDownloadSnapshot ocr_snap = owner_->ocr_download_snapshot_;
        const bool is_downloading =
            (ocr_snap.state == os::OcrDownloadState::Downloading ||
             ocr_snap.state == os::OcrDownloadState::Verifying);

        std::vector<InlineActionBtn> ocr_hdr_btns;
        if (is_downloading) {
            InlineActionBtn cancel_btn{};
            cancel_btn.label = std::wstring(TrZhEn(L"取消下载", L"Cancel"));
            cancel_btn.icon = core::FluentIconGlyph::Cancel;
            cancel_btn.on_click = [this](const RectI&) {
                os::OcrModelManager::Instance().CancelDownload();
            };
            ocr_hdr_btns.push_back(std::move(cancel_btn));
        } else if (models_installed) {
            const double size_mb = static_cast<double>(ocr_mgr.QueryInstalledBytes()) / (1024.0 * 1024.0);
            InlineActionBtn remove_btn{};
            remove_btn.label = I18n::IsEnglish()
                ? std::format(L"Remove models ({:.1f} MB)", size_mb)
                : ZhUiStr(std::format(L"删除模型 ({:.1f} MB)", size_mb));
            remove_btn.icon = core::FluentIconGlyph::Delete;
            remove_btn.danger = true;
            remove_btn.on_click = [this](const RectI&) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                if (cfg.screen_capture_plugin.use_enhanced_ocr) {
                    cfg.screen_capture_plugin.use_enhanced_ocr = false;
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                }
                if (os::OcrModelManager::Instance().DeleteModels()) {
                    owner_->ocr_download_snapshot_ = os::OcrModelManager::Instance().GetSnapshot();
                    owner_->ShowToastInfo(std::wstring(TrZhEn(
                        L"已删除离线模型，已切回系统 OCR",
                        L"Removed offline models; switched back to system OCR")));
                    RebuildRows();
                }
            };
            ocr_hdr_btns.push_back(std::move(remove_btn));
        }

        AddSectionHeader(
            std::wstring(TrZhEn(L"提取文字 (Win+Shift+T)", L"Text extraction (Win+Shift+T)")),
            std::move(ocr_hdr_btns));

        SettingRow ocr_row{};
        ocr_row.kind = RowKind::Toggle;
        ocr_row.title = std::wstring(TrZhEn(
            L"使用 PP-OCRv5 增强 OCR",
            L"Use PP-OCRv5 enhanced OCR"));
        ocr_row.height_dip = kCardRowTallHeightDip;

        if (!runtime_ok) {
            ocr_row.enabled = false;
            ocr_row.toggle_on = false;
            ocr_row.subtitle = std::wstring(TrZhEn(
                L"未检测到系统 onnxruntime.dll",
                L"System onnxruntime.dll not found"));
        } else if (is_downloading) {
            ocr_row.enabled = false;
            ocr_row.toggle_on = true;
            ocr_row.progress_ratio = std::clamp(ocr_snap.progress, 0.02f, 1.0f);
            const int pct = static_cast<int>(std::lround(ocr_row.progress_ratio * 100.0f));
            if (ocr_snap.state == os::OcrDownloadState::Verifying) {
                ocr_row.badge_text = std::wstring(TrZhEn(L"校验中", L"Verifying"));
                ocr_row.subtitle = std::wstring(TrZhEn(L"正在校验模型...", L"Verifying models..."));
            } else {
                ocr_row.badge_text = std::format(L"{}%", pct);
                const double done_mb = static_cast<double>(ocr_snap.bytes_downloaded) / (1024.0 * 1024.0);
                const double tot_mb = static_cast<double>((std::max)(ocr_snap.bytes_total, 1ULL)) / (1024.0 * 1024.0);
                ocr_row.subtitle = I18n::IsEnglish()
                    ? std::format(L"Downloading ({}/{}): {:.1f} / {:.1f} MB",
                        ocr_snap.current_file_index, ocr_snap.total_files, done_mb, tot_mb)
                    : ZhUiStr(std::format(L"下载中 ({}/{}): {:.1f} / {:.1f} MB",
                        ocr_snap.current_file_index, ocr_snap.total_files, done_mb, tot_mb));
            }
        } else if (models_installed) {
            ocr_row.enabled = true;
            ocr_row.toggle_on = app_cfg.screen_capture_plugin.use_enhanced_ocr;
            ocr_row.badge_text = ocr_row.toggle_on
                ? L"PP-OCRv5"
                : std::wstring(TrZhEn(L"已下载", L"Downloaded"));
            ocr_row.subtitle = ocr_row.toggle_on
                ? std::wstring(TrZhEn(L"已替换系统 OCR", L"Replaces system OCR"))
                : std::wstring(TrZhEn(L"当前使用系统 OCR", L"Using system OCR"));
            ocr_row.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.use_enhanced_ocr = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
        } else {
            ocr_row.enabled = true;
            ocr_row.toggle_on = false;
            if (ocr_snap.state == os::OcrDownloadState::Failed && !ocr_snap.error_message.empty()) {
                ocr_row.badge_text = std::wstring(TrZhEn(L"失败", L"Failed"));
                ocr_row.subtitle = std::wstring(TrZhEn(
                    L"下载失败，重新开启可重试",
                    L"Download failed, toggle to retry"));
            } else {
                ocr_row.subtitle = std::wstring(TrZhEn(
                    L"开启后下载离线模型（约 20.5 MB）",
                    L"Downloads offline models (~20.5 MB) when enabled"));
            }
            ocr_row.on_toggle = [this](bool on) {
                if (on && owner_) {
                    owner_->StartEnhancedOcrDownload();
                }
            };
        }
        rows_.push_back(std::move(ocr_row));
    }

    void BuildDisplayTab() {
        if (owner_->displays_.empty()) {
            owner_->RefreshDisplaySnapshots();
        }
        if (!owner_->hardware_loaded_) {
            owner_->RefreshHardwareSnapshots();
        }

        // Group 1: Display device
        AddSectionHeader(std::wstring(TrZhEn(L"显示设备", L"Display device")));

        if (owner_->displays_.empty()) {
            SettingRow empty_r{};
            empty_r.kind = RowKind::EmptyHint;
            empty_r.title = std::wstring(TrZhEn(L"未检测到活动显示器", L"No active display detected"));
            empty_r.height_dip = 48.0f;
            rows_.push_back(std::move(empty_r));
        } else {
            if (owner_->selected_display_index_ >= owner_->displays_.size()) {
                owner_->selected_display_index_ = 0;
            }
            const auto& disp = owner_->displays_[owner_->selected_display_index_];

            // 1. Target Monitor
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"目标显示器", L"Target display"));
                r.subtitle = disp.is_primary
                    ? std::wstring(TrZhEn(L"当前主显示器", L"Primary display"))
                    : disp.device_name;
                r.height_dip = kCardRowTallHeightDip;

                InlineActionBtn combo{};
                combo.label = disp.friendly_name + (owner_->displays_.size() > 1 ? L"  \u25BE" : L"");
                combo.enabled = (owner_->displays_.size() > 1);
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowMonitorDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // 2. Make this my main display (multi-monitor, non-primary)
            if (owner_->displays_.size() > 1 && !disp.is_primary) {
                const std::wstring dev_name = disp.device_name;
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.title = std::wstring(TrZhEn(L"设为主显示器", L"Make this my main display"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn primary_btn{};
                primary_btn.label = std::wstring(TrZhEn(L"设为主屏", L"Make primary"));
                primary_btn.icon = core::FluentIconGlyph::SecondScreen;
                primary_btn.on_click = [this, dev_name](const RectI&) {
                    if (!owner_) return;
                    if (!os::SetPrimaryDisplay(dev_name)) {
                        owner_->ShowToastWarning(std::wstring(TrZhEn(
                            L"切换主显示器失败",
                            L"Failed to set primary display")));
                    }
                    owner_->RefreshDisplaySnapshots();
                    RebuildRows();
                };
                r.buttons.push_back(std::move(primary_btn));
                rows_.push_back(std::move(r));
            }

            // Group 2: Resolution & scale
            AddSectionHeader(std::wstring(TrZhEn(L"分辨率与缩放", L"Resolution & scale")));

            // 3. Resolution (with 15s revert confirmation)
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"显示分辨率", L"Display resolution"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = std::format(L"{} \u00D7 {}  \u25BE", disp.current_width, disp.current_height);
                combo.enabled = !disp.supported_resolutions.empty();
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowResolutionDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // 4. DPI Scale (when supported)
            if (disp.adv.dpi_supported && !disp.adv.dpi_values.empty()) {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"缩放比例", L"Scale"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                const bool is_rec = (disp.adv.current_dpi_percent == disp.adv.recommended_dpi_percent);
                combo.label = std::format(
                    L"{}%{}  \u25BE",
                    disp.adv.current_dpi_percent,
                    is_rec ? TrZhEn(L" (推荐)", L" (Recommended)") : std::wstring_view{});
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowDpiScaleDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // 5. Display Orientation (with 15s revert confirmation)
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"显示方向", L"Display orientation"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = std::wstring(FormatOrientationLabel(disp.adv.orientation)) + L"  \u25BE";
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowOrientationDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // Group 3: Refresh rate & color
            AddSectionHeader(std::wstring(TrZhEn(L"刷新率与色彩", L"Refresh rate & color")));

            // 6. Refresh Rate
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"刷新率", L"Refresh rate"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                if (disp.adv.drr_enabled) {
                    combo.label = std::format(
                        L"{} ({}\u2013{} Hz)  \u25BE",
                        TrZhEn(L"动态", L"Dynamic"),
                        disp.adv.drr_virtual_hz,
                        disp.adv.drr_physical_hz);
                } else {
                    combo.label = std::format(L"{} Hz  \u25BE", disp.current_hz);
                }
                combo.enabled = !disp.supported_hz.empty();
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowRefreshRateDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // 7. Dynamic Refresh Rate (always shown; reflects current refresh rate and grays out when unsupported)
            {
                const std::wstring dev_name = disp.device_name;
                const uint32_t cur_phys_hz =
                    (disp.adv.drr_physical_hz > 0u) ? disp.adv.drr_physical_hz : disp.current_hz;
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"动态刷新率", L"Dynamic refresh rate"));
                r.enabled = disp.adv.drr_supported;
                r.toggle_on = disp.adv.drr_supported && disp.adv.drr_enabled;
                if (disp.adv.drr_supported && disp.adv.drr_virtual_hz > 0u && cur_phys_hz > 0u) {
                    r.subtitle = std::format(
                        L"{} Hz \u2013 {} Hz",
                        disp.adv.drr_virtual_hz,
                        cur_phys_hz);
                } else if (cur_phys_hz < 119u) {
                    r.subtitle = std::wstring(TrZhEn(
                        L"不受支持（当前刷新率过低，需要至少 120 Hz）",
                        L"Not supported (current refresh rate is too low; requires at least 120 Hz)"));
                } else {
                    r.subtitle = std::wstring(TrZhEn(
                        L"不受支持（显示器硬件或驱动未启用可变刷新率）",
                        L"Not supported (VRR/DRR is not enabled on this display or driver)"));
                }
                r.height_dip = kCardRowTallHeightDip;
                if (r.enabled) {
                    r.on_toggle = [this, dev_name](bool next) {
                        if (!owner_) return;
                        if (!os::SetDisplayDrrEnabled(dev_name, next)) {
                            owner_->ShowToastWarning(std::wstring(TrZhEn(
                                L"动态刷新率切换失败",
                                L"Failed to update dynamic refresh rate")));
                        }
                        owner_->RefreshDisplaySnapshots();
                        RebuildRows();
                    };
                }
                rows_.push_back(std::move(r));
            }

            // 8. HDR (always shown; grays out when unsupported)
            {
                const std::wstring dev_name = disp.device_name;
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"使用 HDR", L"Use HDR"));
                r.enabled = disp.adv.hdr_supported;
                r.toggle_on = disp.adv.hdr_supported && disp.adv.hdr_enabled;
                if (!disp.adv.hdr_supported) {
                    r.subtitle = std::wstring(TrZhEn(
                        L"不受支持（当前显示器不支持 HDR）",
                        L"Not supported (HDR is not supported on this display)"));
                }
                r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
                if (r.enabled) {
                    r.on_toggle = [this, dev_name](bool next) {
                        if (!owner_) return;
                        if (!os::SetDisplayHdrEnabled(dev_name, next)) {
                            owner_->ShowToastWarning(std::wstring(TrZhEn(
                                L"HDR 状态切换失败",
                                L"Failed to toggle HDR state")));
                        }
                        owner_->RefreshDisplaySnapshots();
                        RebuildRows();
                    };
                }
                rows_.push_back(std::move(r));
            }
        }

        // Group 4: Precision Touchpad (only when touchpad hardware is present)
        if (owner_->touchpad_snapshot_.present) {
            const auto& tp = owner_->touchpad_snapshot_;
            AddSectionHeader(std::wstring(TrZhEn(L"触控板", L"Touchpad")));

            auto add_tp_toggle = [&](std::wstring title, bool value, auto setter) {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::move(title);
                r.toggle_on = value;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this, setter](bool next_val) {
                    ApplyTouchpadMutation([setter, next_val](os::TouchpadSettingsSnapshot& s) {
                        setter(s, next_val);
                    });
                };
                rows_.push_back(std::move(r));
            };

            add_tp_toggle(
                std::wstring(TrZhEn(
                    L"连接鼠标时保持触控板开启",
                    L"Leave touchpad on when a mouse is connected")),
                tp.allow_active_when_mouse_present,
                [](os::TouchpadSettingsSnapshot& s, bool v) { s.allow_active_when_mouse_present = v; });

            // Touchpad sensitivity
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"触控板灵敏度", L"Touchpad sensitivity"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = std::wstring(FormatTouchpadSensitivityLabel(tp.sensitivity_level));
                combo.dropdown_chevron = true;
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowTouchpadSensitivityDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            // Cursor speed
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"光标速度", L"Cursor speed"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn combo{};
                combo.label = FormatTouchpadCursorSpeedLabel(tp.cursor_speed);
                combo.dropdown_chevron = true;
                combo.on_click = [this](const RectI& anchor_px) {
                    ShowTouchpadCursorSpeedDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(combo));
                rows_.push_back(std::move(r));
            }

            if (tp.feedback_supported) {
                add_tp_toggle(
                    std::wstring(TrZhEn(L"触觉反馈", L"Touchpad feedback")),
                    tp.feedback_enabled,
                    [](os::TouchpadSettingsSnapshot& s, bool v) { s.feedback_enabled = v; });
            }

            // Collapsible Touchpad Gestures row (collapsed by default, click full row to expand)
            {
                SettingRow r{};
                r.kind = RowKind::Disclosure;
                r.title = std::wstring(TrZhEn(L"触控手势", L"Touchpad gestures"));
                r.toggle_on = touchpad_gestures_expanded_;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this](bool next_val) {
                    touchpad_gestures_expanded_ = next_val;
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            if (touchpad_gestures_expanded_) {
                add_tp_toggle(
                    std::wstring(TrZhEn(L"单指轻击点击", L"Tap with a single finger to single-click")),
                    tp.tap_enabled,
                    [](os::TouchpadSettingsSnapshot& s, bool v) { s.tap_enabled = v; });

                add_tp_toggle(
                    std::wstring(TrZhEn(L"双指轻击右键", L"Tap with two fingers to right-click")),
                    tp.two_finger_tap_enabled,
                    [](os::TouchpadSettingsSnapshot& s, bool v) { s.two_finger_tap_enabled = v; });

                add_tp_toggle(
                    std::wstring(TrZhEn(L"双击并拖动以多选", L"Tap twice and drag to multi-select")),
                    tp.tap_and_drag_enabled,
                    [](os::TouchpadSettingsSnapshot& s, bool v) { s.tap_and_drag_enabled = v; });

                // Two-finger scrolling direction
                {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.title = std::wstring(TrZhEn(L"双指滚动方向", L"Scrolling direction"));
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = std::wstring(
                        FormatTouchpadScrollDirectionLabel(tp.scroll_direction_reversed));
                    combo.dropdown_chevron = true;
                    combo.on_click = [this](const RectI& anchor_px) {
                        ShowTouchpadScrollDirectionDropdownMenu(anchor_px);
                    };
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                }

                add_tp_toggle(
                    std::wstring(TrZhEn(L"双指捏合缩放", L"Pinch to zoom")),
                    tp.zoom_enabled,
                    [](os::TouchpadSettingsSnapshot& s, bool v) { s.zoom_enabled = v; });
            }
        }

        // Group 5: Printers & scanners
        {
            std::vector<InlineActionBtn> prt_hdr_btns;
            {
                InlineActionBtn add_btn{};
                add_btn.label = std::wstring(TrZhEn(L"添加打印机", L"Add printer"));
                add_btn.icon = core::FluentIconGlyph::Add;
                add_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->HideDialog(true);
                    os::LaunchPrinterAddWizard();
                };
                prt_hdr_btns.push_back(std::move(add_btn));

                InlineActionBtn scan_btn{};
                scan_btn.label = std::wstring(TrZhEn(L"扫描", L"Scan"));
                scan_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->HideDialog(true);
                    os::LaunchScannerWizard();
                };
                prt_hdr_btns.push_back(std::move(scan_btn));

                InlineActionBtn ref_btn{};
                ref_btn.label = std::wstring(TrZhEn(L"刷新", L"Refresh"));
                ref_btn.icon = core::FluentIconGlyph::Refresh;
                ref_btn.on_click = [this](const RectI&) {
                    if (owner_) {
                        owner_->RefreshPrintersAsync();
                        RebuildRows();
                    }
                };
                prt_hdr_btns.push_back(std::move(ref_btn));
            }
            AddSectionHeader(
                std::wstring(TrZhEn(L"打印机与扫描仪", L"Printers & scanners")),
                std::move(prt_hdr_btns));

            const auto& prt = owner_->printers_snapshot_;
            if (owner_->printers_loading_ && prt.printers.empty()) {
                SettingRow hint{};
                hint.kind = RowKind::EmptyHint;
                hint.title = std::wstring(TrZhEn(
                    L"正在加载打印机列表...",
                    L"Loading printers..."));
                hint.height_dip = 48.0f;
                rows_.push_back(std::move(hint));
            } else if (prt.spooler_state == os::SpoolerServiceState::Disabled) {
                SettingRow hint{};
                hint.kind = RowKind::EmptyHint;
                hint.title = std::wstring(TrZhEn(
                    L"打印后台处理程序 (Spooler) 已禁用",
                    L"Print Spooler service is disabled"));
                hint.height_dip = 48.0f;
                rows_.push_back(std::move(hint));
            } else if (prt.spooler_state != os::SpoolerServiceState::Running) {
                SettingRow hint{};
                hint.kind = RowKind::EmptyHint;
                hint.title = std::wstring(TrZhEn(
                    L"打印后台处理程序 (Spooler) 未运行",
                    L"Print Spooler service is not running"));
                hint.height_dip = 48.0f;
                rows_.push_back(std::move(hint));
            } else if (prt.printers.empty()) {
                SettingRow hint{};
                hint.kind = RowKind::EmptyHint;
                hint.title = std::wstring(TrZhEn(
                    L"未检测到已安装的打印机",
                    L"No printers installed"));
                hint.height_dip = 48.0f;
                rows_.push_back(std::move(hint));
            } else {
                for (const auto& entry : prt.printers) {
                    const std::wstring printer_name = entry.name;
                    const bool is_default = entry.is_default;

                    SettingRow r{};
                    r.kind = RowKind::ActionPair;
                    r.title = entry.name;
                    if (is_default) {
                        r.badge_text = std::wstring(TrZhEn(L"默认", L"Default"));
                    }
                    r.subtitle = FormatPrinterSubtitle(entry);
                    r.height_dip = kCardRowTallHeightDip;

                    InlineActionBtn queue_btn{};
                    queue_btn.label = std::wstring(TrZhEn(L"队列", L"Queue"));
                    queue_btn.icon = core::FluentIconGlyph::Print;
                    queue_btn.on_click = [this, printer_name](const RectI&) {
                        if (owner_) owner_->HideDialog(true);
                        os::LaunchPrinterQueue(printer_name);
                    };
                    r.buttons.push_back(std::move(queue_btn));

                    InlineActionBtn manage_btn{};
                    manage_btn.label = std::wstring(TrZhEn(L"操作", L"Manage"));
                    manage_btn.dropdown_chevron = true;
                    manage_btn.on_click = [this, printer_name, is_default](const RectI& anchor_px) {
                        ShowPrinterManageMenu(printer_name, is_default, anchor_px);
                    };
                    r.buttons.push_back(std::move(manage_btn));

                    rows_.push_back(std::move(r));
                }
            }
        }

        // Group 6: Input devices (buttons stacked on a new flush-left line below header, no shared card box)
        {
            std::vector<InlineActionBtn> input_hdr_btns;
            {
                InlineActionBtn mouse_btn{};
                mouse_btn.label = std::wstring(TrZhEn(L"鼠标属性", L"Mouse properties"));
                mouse_btn.icon = core::FluentIconGlyph::Mouse;
                mouse_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->HideDialog(true);
                    LaunchHardwareTool(L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl,,0");
                };
                input_hdr_btns.push_back(std::move(mouse_btn));

                InlineActionBtn kb_btn{};
                kb_btn.label = std::wstring(TrZhEn(L"键盘属性", L"Keyboard properties"));
                kb_btn.icon = core::FluentIconGlyph::Keyboard;
                kb_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->HideDialog(true);
                    LaunchHardwareTool(L"rundll32.exe", L"shell32.dll,Control_RunDLL main.cpl,@1");
                };
                input_hdr_btns.push_back(std::move(kb_btn));

                InlineActionBtn sound_btn{};
                sound_btn.label = std::wstring(TrZhEn(L"声音设备", L"Sound devices"));
                sound_btn.icon = core::FluentIconGlyph::AudioOutput;
                sound_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->HideDialog(true);
                    LaunchHardwareTool(L"rundll32.exe", L"shell32.dll,Control_RunDLL mmsys.cpl");
                };
                input_hdr_btns.push_back(std::move(sound_btn));
            }
            AddSectionHeader(
                std::wstring(TrZhEn(L"输入设备", L"Input devices")),
                std::move(input_hdr_btns),
                {},
                true);
        }
    }

    void ShowDefenderCpuLoadMenu(uint8_t current_pct, const RectI& anchor_px) {
        if (!owner_) return;
        std::vector<ui::PopupMenuItem> items;
        constexpr std::array<uint8_t, 7> kPresets = {5, 10, 20, 30, 50, 75, 100};
        for (uint8_t pct : kPresets) {
            ui::PopupMenuItem it{};
            it.label = (pct == 50)
                ? std::wstring(TrZhEn(L"50%（默认）", L"50% (Default)"))
                : std::format(L"{}%", pct);
            it.icon = (pct == current_pct) ? core::FluentIconGlyph::CheckMark
                                           : core::FluentIconGlyph::None;
            it.on_invoke = [dlg = owner_, pct]() {
                if (dlg) {
                    dlg->SetDefenderPreferenceAsync(
                        L"ScanAvgCPULoadFactor",
                        static_cast<int32_t>(pct),
                        std::wstring(TrZhEn(L"扫描最大 CPU 占用", L"Max scan CPU usage")));
                }
            };
            items.push_back(std::move(it));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowDefenderSamplesConsentMenu(uint8_t current_mode, const RectI& anchor_px) {
        if (!owner_) return;
        struct Opt {
            uint8_t val;
            std::wstring_view zh;
            std::wstring_view en;
        };
        constexpr std::array<Opt, 4> kOpts = {{
            {1, L"自动发送安全样本", L"Send safe samples automatically"},
            {0, L"总是提示", L"Always prompt"},
            {2, L"从不发送", L"Never send"},
            {3, L"自动发送所有样本", L"Send all samples automatically"},
        }};
        std::vector<ui::PopupMenuItem> items;
        for (const auto& opt : kOpts) {
            ui::PopupMenuItem it{};
            it.label = std::wstring(TrZhEn(opt.zh, opt.en));
            it.icon = (opt.val == current_mode) ? core::FluentIconGlyph::CheckMark
                                                : core::FluentIconGlyph::None;
            const uint8_t val = opt.val;
            it.on_invoke = [dlg = owner_, val]() {
                if (dlg) {
                    dlg->SetDefenderPreferenceAsync(
                        L"SubmitSamplesConsent",
                        static_cast<int32_t>(val),
                        std::wstring(TrZhEn(L"自动样本提交", L"Automatic sample submission")));
                }
            };
            items.push_back(std::move(it));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void BuildSecurityTab() {
        if (!owner_->defender_status_loaded_ && !owner_->defender_status_loading_) {
            owner_->RefreshDefenderStatusAsync();
        }

        const auto& st = owner_->defender_status_;
        const auto& adm = owner_->defender_admin_;
        const bool busy = owner_->defender_op_busy_ || owner_->defender_scan_running_;

        auto format_action_label = [](uint8_t action_id, bool is_active) -> std::wstring_view {
            if (is_active) return TrZhEn(L"活跃威胁", L"Active");
            switch (action_id) {
                case 1:  return TrZhEn(L"已清除", L"Cleaned");
                case 2:  return TrZhEn(L"已隔离", L"Quarantined");
                case 3:  return TrZhEn(L"已删除", L"Removed");
                case 6:  return TrZhEn(L"已允许", L"Allowed");
                case 10: return TrZhEn(L"已阻止", L"Blocked");
                default: return TrZhEn(L"已记录", L"Logged");
            }
        };

        auto format_samples_label = [](uint8_t mode) -> std::wstring_view {
            switch (mode) {
                case 0:  return TrZhEn(L"总是提示", L"Always prompt");
                case 1:  return TrZhEn(L"自动发送安全样本", L"Send safe samples");
                case 2:  return TrZhEn(L"从不发送", L"Never send");
                case 3:  return TrZhEn(L"自动发送所有样本", L"Send all samples");
                default: return TrZhEn(L"默认", L"Default");
            }
        };

        // --------------------------------------------------------------------
        // Top InfoBar: Active Windows Security status alerts (same source as systray icon)
        // Rendered as a standalone top status banner without a settings section header.
        // --------------------------------------------------------------------
        if (!st.security_health_alerts.empty()) {
            auto format_pillar_name = [](os::SecurityHealthPillar pillar) -> std::wstring_view {
                using P = os::SecurityHealthPillar;
                switch (pillar) {
                    case P::VirusAndThreat:     return TrZhEn(L"病毒与威胁防护", L"Virus & threat");
                    case P::FirewallAndNetwork: return TrZhEn(L"防火墙与网络", L"Firewall & network");
                    case P::DevicePerformance:  return TrZhEn(L"设备性能与运行状况", L"Device performance");
                    case P::AppAndBrowser:      return TrZhEn(L"应用和浏览器控制", L"App & browser control");
                    case P::AccountProtection:  return TrZhEn(L"账户保护", L"Account protection");
                    case P::DeviceSecurity:     return TrZhEn(L"设备安全性", L"Device security");
                    case P::DataProtection:     return TrZhEn(L"数据保护", L"Data protection");
                    case P::OsProtection:       return TrZhEn(L"系统保护", L"OS protection");
                    case P::WebProtection:      return TrZhEn(L"网页保护", L"Web protection");
                    case P::PuaProtection:      return TrZhEn(L"应用保护", L"App protection");
                    default:                    return TrZhEn(L"Windows 安全中心", L"Windows Security");
                }
            };

            auto describe_alert = [&](const os::SecurityHealthAlert& alert,
                                      std::wstring& out_title,
                                      std::wstring& out_detail) {
                const std::wstring_view pillar_name = format_pillar_name(alert.pillar);
                std::wstring_view sub_view;
                switch (alert.status_code) {
                    // Device Security (HardwareShield)
                    case 2004:
                        out_title = std::wstring(TrZhEn(L"内存完整性已关闭", L"Memory integrity is off"));
                        sub_view = TrZhEn(L"内核隔离未启用", L"Core isolation");
                        break;
                    case 2038:
                        out_title = std::wstring(TrZhEn(L"内核堆栈保护已关闭", L"Hardware stack protection is off"));
                        sub_view = TrZhEn(L"内核隔离未启用", L"Core isolation");
                        break;
                    case 2030:
                        out_title = std::wstring(TrZhEn(L"内核隔离保护已关闭", L"Core isolation is off"));
                        sub_view = TrZhEn(L"多项保护未启用", L"Multiple features off");
                        break;
                    case 2032:
                        out_title = std::wstring(TrZhEn(L"本地安全机构保护已关闭", L"LSA protection is off"));
                        sub_view = TrZhEn(L"内核隔离未启用", L"Core isolation");
                        break;
                    case 2000:
                        out_title = std::wstring(TrZhEn(L"安全启动已关闭", L"Secure Boot is off"));
                        sub_view = TrZhEn(L"UEFI 安全启动未启用", L"UEFI Secure Boot");
                        break;
                    case 2048:
                    case 2049:
                    case 2052:
                    case 2054:
                    case 2059:
                    case 2060:
                        out_title = std::wstring(TrZhEn(L"安全启动状态异常", L"Secure Boot needs attention"));
                        sub_view = TrZhEn(L"证书或固件更新警告", L"Certificate or firmware");
                        break;
                    case 2009:
                    case 2037:
                        out_title = std::wstring(TrZhEn(L"设备加密建议", L"Device encryption"));
                        sub_view = TrZhEn(L"建议备份恢复密钥", L"Backup recovery key");
                        break;
                    case 2024:
                    case 2042:
                        out_title = std::wstring(TrZhEn(L"安全处理器 (TPM) 异常", L"TPM needs attention"));
                        sub_view = TrZhEn(L"安全芯片状态警告", L"Security processor");
                        break;
                    case 2026:
                        out_title = std::wstring(TrZhEn(L"固件保护已关闭", L"Firmware protection is off"));
                        sub_view = TrZhEn(L"System Guard 未启用", L"System Guard");
                        break;
                    case 2014:
                    case 2016:
                    case 2018:
                    case 2020:
                        out_title = std::wstring(TrZhEn(L"平台完整性异常", L"Platform resiliency alert"));
                        sub_view = TrZhEn(L"硬件启动状态警告", L"Boot health warning");
                        break;

                    // Account Protection
                    case 104:
                        out_title = std::wstring(TrZhEn(L"未登录 Microsoft 账户", L"Sign in with Microsoft account"));
                        sub_view = TrZhEn(L"系统账户建议", L"Account suggestion");
                        break;
                    case 110:
                        out_title = std::wstring(TrZhEn(L"Microsoft 账户待验证", L"Verify Microsoft account"));
                        sub_view = TrZhEn(L"账户身份验证提醒", L"Verification needed");
                        break;
                    case 113:
                        out_title = std::wstring(TrZhEn(L"建议设置 Windows Hello", L"Set up Windows Hello"));
                        sub_view = TrZhEn(L"快捷登录建议", L"Sign-in suggestion");
                        break;
                    case 117:
                    case 118:
                    case 119:
                        out_title = std::wstring(TrZhEn(L"Windows Hello 异常", L"Windows Hello needs attention"));
                        sub_view = TrZhEn(L"登录选项需处理", L"Sign-in options");
                        break;

                    // Virus & Threat Protection / PUA
                    case 4:
                    case 5:
                        out_title = std::wstring(TrZhEn(L"Defender 服务异常", L"Defender service stopped"));
                        sub_view = TrZhEn(L"防护引擎不可用", L"Engine unavailable");
                        break;
                    case 6:
                    case 22:
                        out_title = std::wstring(TrZhEn(L"检测到活跃威胁", L"Active threats detected"));
                        sub_view = TrZhEn(L"请在下方隔离区处理", L"Review in quarantine below");
                        break;
                    case 7:
                        out_title = std::wstring(TrZhEn(L"实时保护已关闭", L"Real-time protection is off"));
                        sub_view = TrZhEn(L"可在下方设置中开启", L"Re-enable below");
                        break;
                    case 8:
                    case 13:
                    case 14:
                        out_title = std::wstring(TrZhEn(L"建议执行病毒扫描", L"Virus scan recommended"));
                        sub_view = TrZhEn(L"定期安全检查", L"Scan due");
                        break;
                    case 9:
                    case 137:
                        out_title = std::wstring(TrZhEn(L"需要重启设备", L"Restart required"));
                        sub_view = TrZhEn(L"重启以完成安全操作", L"Finish security actions");
                        break;
                    case 11:
                    case 12:
                    case 18:
                        out_title = std::wstring(TrZhEn(L"病毒定义库已过期", L"Definitions out of date"));
                        sub_view = TrZhEn(L"建议更新定义库", L"Update recommended");
                        break;
                    case 15:
                        out_title = std::wstring(TrZhEn(L"云保护已关闭", L"Cloud protection is off"));
                        sub_view = TrZhEn(L"可在下方设置中开启", L"Re-enable below");
                        break;
                    case 16:
                        out_title = std::wstring(TrZhEn(L"自动样本提交已关闭", L"Sample submission is off"));
                        sub_view = TrZhEn(L"可在下方设置中调整", L"Adjust below");
                        break;
                    case 17:
                        out_title = std::wstring(TrZhEn(L"防篡改保护已关闭", L"Tamper protection is off"));
                        sub_view = TrZhEn(L"安全保护未启用", L"Protection disabled");
                        break;
                    case 21:
                        out_title = std::wstring(TrZhEn(L"PUA 拦截已关闭", L"PUA blocking is off"));
                        sub_view = TrZhEn(L"可在下方设置中开启", L"Re-enable below");
                        break;

                    // Firewall & Network
                    case 25:
                    case 26:
                    case 28:
                    case 29:
                    case 30:
                    case 31:
                        out_title = std::wstring(TrZhEn(L"Windows 防火墙已关闭", L"Windows Firewall is off"));
                        sub_view = TrZhEn(L"部分网络防护未启用", L"Profile disabled");
                        break;

                    // App & Browser Control
                    case 47:
                    case 48:
                    case 49:
                    case 50:
                        out_title = std::wstring(TrZhEn(L"SmartScreen 保护已关闭", L"SmartScreen is off"));
                        sub_view = TrZhEn(L"基于声誉的保护未开启", L"Reputation protection");
                        break;

                    // Device Performance & Health
                    case 36:
                    case 37:
                        out_title = std::wstring(TrZhEn(L"存储健康状态警告", L"Storage health alert"));
                        sub_view = TrZhEn(L"磁盘空间或状态异常", L"Low space or issue");
                        break;
                    case 39:
                    case 40:
                        out_title = std::wstring(TrZhEn(L"电池续航设置建议", L"Battery life suggestion"));
                        sub_view = TrZhEn(L"亮度或睡眠超时建议", L"Power settings");
                        break;
                    case 41:
                    case 42:
                        out_title = std::wstring(TrZhEn(L"设备驱动程序异常", L"Device driver issue"));
                        sub_view = TrZhEn(L"驱动异常或待更新", L"Update or repair driver");
                        break;
                    case 43:
                        out_title = std::wstring(TrZhEn(L"应用可靠性警告", L"App reliability alert"));
                        sub_view = TrZhEn(L"近期存在应用异常", L"Recent app errors");
                        break;
                    case 44:
                        out_title = std::wstring(TrZhEn(L"Windows 时间服务已禁用", L"Time service disabled"));
                        sub_view = TrZhEn(L"时间同步未启用", L"Time sync off");
                        break;

                    // Data Protection (OneDrive)
                    case 132:
                    case 133:
                        out_title = std::wstring(TrZhEn(L"勒索软件恢复建议", L"Ransomware data recovery"));
                        sub_view = TrZhEn(L"建议启用 OneDrive 备份", L"OneDrive backup");
                        break;

                    default:
                        out_title = I18n::IsEnglish()
                            ? std::format(L"{} alert", pillar_name)
                            : ZhUiStr(std::format(L"{} 存在警告", pillar_name));
                        out_detail = I18n::IsEnglish()
                            ? std::format(L"Status #{}", alert.status_code)
                            : ZhUiStr(std::format(L"状态码 #{}", alert.status_code));
                        return;
                }

                out_detail = I18n::IsEnglish()
                    ? std::format(L"{} · {}", pillar_name, sub_view)
                    : ZhUiStr(std::format(L"{} · {}", pillar_name, sub_view));
            };

            for (const auto& alert : st.security_health_alerts) {
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.height_dip = kCardRowTallHeightDip;
                r.exclude_from_unified_width = true;
                r.alert_tone = (alert.severity == os::SecurityHealthSeverity::Error) ? 2u : 1u;
                describe_alert(alert, r.title, r.subtitle);

                if (alert.dismissible) {
                    InlineActionBtn dismiss_btn{};
                    dismiss_btn.label = std::wstring(TrZhEn(L"忽略", L"Dismiss"));
                    dismiss_btn.enabled = !owner_->defender_op_busy_;
                    const auto pillar = alert.pillar;
                    const uint32_t code = alert.status_code;
                    dismiss_btn.on_click = [this, pillar, code](const RectI&) {
                        if (owner_) {
                            owner_->DismissSecurityHealthAlertAsync(pillar, code);
                        }
                    };
                    r.buttons.push_back(std::move(dismiss_btn));
                } else if (alert.pillar == os::SecurityHealthPillar::FirewallAndNetwork) {
                    InlineActionBtn fw_btn{};
                    fw_btn.label = std::wstring(TrZhEn(L"打开防火墙", L"Open Firewall"));
                    fw_btn.on_click = [this](const RectI&) {
                        if (owner_) owner_->LaunchWindowsFirewallCpl();
                    };
                    r.buttons.push_back(std::move(fw_btn));
                } else if (alert.pillar == os::SecurityHealthPillar::VirusAndThreat &&
                           (alert.status_code == 11u || alert.status_code == 12u || alert.status_code == 18u)) {
                    InlineActionBtn upd_btn{};
                    upd_btn.label = std::wstring(TrZhEn(L"更新病毒库", L"Update definitions"));
                    upd_btn.enabled = !busy;
                    upd_btn.on_click = [this](const RectI&) {
                        if (owner_) owner_->RunDefenderSignatureUpdateAsync();
                    };
                    r.buttons.push_back(std::move(upd_btn));
                } else if (alert.pillar == os::SecurityHealthPillar::VirusAndThreat &&
                           (alert.status_code == 8u || alert.status_code == 13u || alert.status_code == 14u)) {
                    InlineActionBtn scan_btn{};
                    scan_btn.label = std::wstring(TrZhEn(L"快速扫描", L"Quick scan"));
                    scan_btn.enabled = !busy;
                    scan_btn.on_click = [this](const RectI&) {
                        if (owner_) owner_->RunDefenderScanAsync(1);
                    };
                    r.buttons.push_back(std::move(scan_btn));
                }

                rows_.push_back(std::move(r));
            }
        }

        // --------------------------------------------------------------------
        // Group 1: Protection overview & on-demand scans
        // --------------------------------------------------------------------
        AddSectionHeader(
            std::wstring(TrZhEn(L"病毒与威胁防护", L"Virus & threat protection")));

        // Status summary + Quick Scan / Update Definitions (Medium-IL, no UAC)
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = L"Microsoft Defender";
            r.height_dip = kCardRowTallHeightDip;

            if (owner_->defender_status_loading_ && !owner_->defender_status_loaded_) {
                r.badge_text = std::wstring(TrZhEn(L"查询中", L"Loading"));
                r.subtitle = std::wstring(TrZhEn(
                    L"正在获取防护状态...",
                    L"Checking protection status..."));
            } else if (!st.query_succeeded) {
                r.badge_text = st.service_running
                    ? std::wstring(TrZhEn(L"状态未知", L"Unknown"))
                    : std::wstring(TrZhEn(L"服务未运行", L"Stopped"));
                r.subtitle = std::wstring(TrZhEn(
                    L"无法读取 Defender 状态",
                    L"Unable to query Defender status"));
            } else {
                if (st.realtime_protection_enabled) {
                    r.badge_text = st.tamper_protected
                        ? std::wstring(TrZhEn(L"保护已启用 · 防篡改", L"Protected · Tamper"))
                        : std::wstring(TrZhEn(L"保护已启用", L"Protected"));
                } else {
                    r.badge_text = std::wstring(TrZhEn(L"实时保护已关闭", L"Real-time off"));
                }

                if (!owner_->defender_busy_label_.empty()) {
                    r.subtitle = owner_->defender_busy_label_;
                } else {
                    const std::wstring sig_ver = st.signature_version.empty()
                        ? std::wstring(TrZhEn(L"未知", L"Unknown"))
                        : st.signature_version;
                    if (st.signature_last_updated.empty()) {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Definitions {}", sig_ver)
                            : ZhUiStr(std::format(L"病毒库 {}", sig_ver));
                    } else {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Definitions {} · {}", sig_ver, st.signature_last_updated)
                            : ZhUiStr(std::format(L"病毒库 {} · {}", sig_ver, st.signature_last_updated));
                    }
                }
            }

            InlineActionBtn scan_btn{};
            scan_btn.label = owner_->defender_scan_running_
                ? std::wstring(TrZhEn(L"扫描中...", L"Scanning..."))
                : std::wstring(TrZhEn(L"快速扫描", L"Quick scan"));
            scan_btn.enabled = !busy;
            scan_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->RunDefenderScanAsync(1);
            };
            r.buttons.push_back(std::move(scan_btn));

            InlineActionBtn upd_btn{};
            upd_btn.label = std::wstring(TrZhEn(L"更新病毒库", L"Update definitions"));
            upd_btn.enabled = !busy;
            upd_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->RunDefenderSignatureUpdateAsync();
            };
            r.buttons.push_back(std::move(upd_btn));

            rows_.push_back(std::move(r));
        }

        // Custom / Full scan & Cancel scan
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"按需扫描", L"On-demand scans"));
            if (st.query_succeeded && !st.quick_scan_end_time.empty()) {
                r.subtitle = I18n::IsEnglish()
                    ? std::format(L"Last quick scan: {}", st.quick_scan_end_time)
                    : ZhUiStr(std::format(L"上次快速扫描：{}", st.quick_scan_end_time));
                r.height_dip = kCardRowTallHeightDip;
            } else {
                r.height_dip = kCardRowCompactHeightDip;
            }

            InlineActionBtn file_btn{};
            file_btn.label = std::wstring(TrZhEn(L"扫描文件", L"Scan file"));
            file_btn.enabled = !busy;
            file_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseAndScanDefenderTarget(false);
            };
            r.buttons.push_back(std::move(file_btn));

            InlineActionBtn dir_btn{};
            dir_btn.label = std::wstring(TrZhEn(L"扫描目录", L"Scan folder"));
            dir_btn.enabled = !busy;
            dir_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->BrowseAndScanDefenderTarget(true);
            };
            r.buttons.push_back(std::move(dir_btn));

            if (owner_->defender_scan_running_) {
                InlineActionBtn cancel_btn{};
                cancel_btn.label = std::wstring(TrZhEn(L"取消扫描", L"Cancel scan"));
                cancel_btn.danger = true;
                cancel_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->CancelDefenderScanAsync();
                };
                r.buttons.push_back(std::move(cancel_btn));
            } else {
                InlineActionBtn full_btn{};
                full_btn.label = std::wstring(TrZhEn(L"全盘扫描", L"Full scan"));
                full_btn.enabled = !busy;
                full_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->RunDefenderScanAsync(2);
                };
                r.buttons.push_back(std::move(full_btn));
            }

            rows_.push_back(std::move(r));
        }

        // --------------------------------------------------------------------
        // Group 2: Quarantine
        // --------------------------------------------------------------------
        {
            std::vector<InlineActionBtn> hdr_btns;
            if (adm.loaded) {
                if (!adm.quarantine_items.empty()) {
                    InlineActionBtn restore_all{};
                    restore_all.label = std::wstring(TrZhEn(L"全部还原", L"Restore all"));
                    restore_all.danger = true;
                    restore_all.enabled = !owner_->defender_op_busy_ && !owner_->defender_admin_loading_;
                    restore_all.on_click = [this](const RectI&) {
                        if (owner_) owner_->RestoreAllDefenderQuarantineAsync();
                    };
                    hdr_btns.push_back(std::move(restore_all));
                }
                InlineActionBtn ref_q{};
                ref_q.label = owner_->defender_admin_loading_
                    ? std::wstring(TrZhEn(L"刷新中...", L"Refreshing..."))
                    : std::wstring(TrZhEn(L"刷新", L"Refresh"));
                ref_q.icon = core::FluentIconGlyph::ShieldAdmin;
                ref_q.enabled = !owner_->defender_admin_loading_ && !owner_->defender_op_busy_;
                ref_q.on_click = [this](const RectI&) {
                    if (owner_) owner_->LoadDefenderAdminSnapshotAsync();
                };
                hdr_btns.push_back(std::move(ref_q));
            }

            AddSectionHeader(
                std::wstring(TrZhEn(L"隔离区", L"Quarantine")),
                std::move(hdr_btns));
        }

        if (!adm.loaded) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"隔离区项目", L"Quarantined items"));
            r.subtitle = std::wstring(TrZhEn(
                L"需要管理员权限以查看隔离区与排除项",
                L"Admin permission required to view quarantine & exclusions"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn btn{};
            btn.label = owner_->defender_admin_loading_
                ? std::wstring(TrZhEn(L"加载中...", L"Loading..."))
                : std::wstring(TrZhEn(L"加载", L"Load"));
            btn.icon = core::FluentIconGlyph::ShieldAdmin;
            btn.enabled = !owner_->defender_admin_loading_ && !owner_->defender_op_busy_;
            btn.on_click = [this](const RectI&) {
                if (owner_) owner_->LoadDefenderAdminSnapshotAsync();
            };
            r.buttons.push_back(std::move(btn));
            rows_.push_back(std::move(r));
        } else if (adm.quarantine_items.empty()) {
            SettingRow r{};
            r.kind = RowKind::EmptyHint;
            r.title = std::wstring(TrZhEn(
                L"暂无已隔离项目",
                L"No quarantined items"));
            r.height_dip = 46.0f;
            rows_.push_back(std::move(r));
        } else {
            for (const auto& item : adm.quarantine_items) {
                SettingRow r{};
                r.kind = RowKind::CustomScanRoot;
                r.title = item.threat_name.empty()
                    ? std::wstring(TrZhEn(L"已隔离项目", L"Quarantined item"))
                    : item.threat_name;
                const std::wstring path_disp =
                    item.file_path.empty() ? item.raw_resource : item.file_path;
                r.subtitle = item.quarantine_time_utc.empty()
                    ? path_disp
                    : std::format(L"{}  ·  {} UTC", path_disp, item.quarantine_time_utc);
                r.height_dip = kCardRowTallHeightDip;

                if (!item.file_path.empty()) {
                    InlineActionBtn excl_restore{};
                    excl_restore.label = std::wstring(TrZhEn(L"还原并排除", L"Restore & exclude"));
                    excl_restore.enabled = !owner_->defender_op_busy_;
                    excl_restore.on_click = [this, item](const RectI&) {
                        if (owner_) owner_->RestoreDefenderQuarantineItemAsync(item, true);
                    };
                    r.buttons.push_back(std::move(excl_restore));
                }

                InlineActionBtn restore_only{};
                restore_only.label = std::wstring(TrZhEn(L"还原", L"Restore"));
                restore_only.enabled = !owner_->defender_op_busy_;
                restore_only.on_click = [this, item](const RectI&) {
                    if (owner_) owner_->RestoreDefenderQuarantineItemAsync(item, false);
                };
                r.buttons.push_back(std::move(restore_only));

                rows_.push_back(std::move(r));
            }
        }

        // Recent threat detections (Medium-IL read-only)
        if (!st.recent_threats.empty()) {
            AddSectionHeader(std::wstring(TrZhEn(L"保护历史记录", L"Protection history")));
            for (const auto& rec : st.recent_threats) {
                SettingRow r{};
                r.kind = RowKind::ActionPair;
                r.title = rec.threat_name;
                r.badge_text = std::wstring(format_action_label(rec.cleaning_action_id, rec.is_active));
                std::wstring first_res = rec.resources.empty()
                    ? std::wstring(TrZhEn(L"无路径详情", L"No resource path"))
                    : rec.resources.front();
                r.subtitle = rec.detection_time.empty()
                    ? first_res
                    : std::format(L"{} · {}", rec.detection_time, first_res);
                r.height_dip = kCardRowTallHeightDip;
                rows_.push_back(std::move(r));
            }
        }

        // --------------------------------------------------------------------
        // Group 3: Exclusions
        // --------------------------------------------------------------------
        {
            std::vector<InlineActionBtn> hdr_btns;
            {
                InlineActionBtn add_file{};
                add_file.label = std::wstring(TrZhEn(L"添加文件", L"Add file"));
                add_file.icon = core::FluentIconGlyph::Add;
                add_file.enabled = !owner_->defender_op_busy_;
                add_file.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseAndAddDefenderExclusion(false);
                };
                hdr_btns.push_back(std::move(add_file));
            }
            {
                InlineActionBtn add_dir{};
                add_dir.label = std::wstring(TrZhEn(L"添加目录", L"Add folder"));
                add_dir.icon = core::FluentIconGlyph::Folder;
                add_dir.enabled = !owner_->defender_op_busy_;
                add_dir.on_click = [this](const RectI&) {
                    if (owner_) owner_->BrowseAndAddDefenderExclusion(true);
                };
                hdr_btns.push_back(std::move(add_dir));
            }
            AddSectionHeader(
                std::wstring(TrZhEn(L"排除项", L"Exclusions")),
                std::move(hdr_btns));
        }

        if (!adm.loaded) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"系统排除项", L"System exclusions"));
            r.subtitle = std::wstring(TrZhEn(
                L"同步读写 Windows Defender 排除列表，需管理员权限以查看现有项",
                L"Synced with Windows Defender; admin permission required to view existing items"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn btn{};
            btn.label = owner_->defender_admin_loading_
                ? std::wstring(TrZhEn(L"加载中...", L"Loading..."))
                : std::wstring(TrZhEn(L"加载", L"Load"));
            btn.icon = core::FluentIconGlyph::ShieldAdmin;
            btn.enabled = !owner_->defender_admin_loading_ && !owner_->defender_op_busy_;
            btn.on_click = [this](const RectI&) {
                if (owner_) owner_->LoadDefenderAdminSnapshotAsync();
            };
            r.buttons.push_back(std::move(btn));
            rows_.push_back(std::move(r));
        } else if (adm.exclusion_paths.empty() &&
                   adm.exclusion_processes.empty() &&
                   adm.exclusion_extensions.empty()) {
            SettingRow r{};
            r.kind = RowKind::EmptyHint;
            r.title = std::wstring(TrZhEn(
                L"暂无排除项",
                L"No exclusions configured"));
            r.height_dip = 46.0f;
            rows_.push_back(std::move(r));
        } else {
            auto add_excl_rows = [&](const std::vector<std::wstring>& list,
                                     os::DefenderExclusionKind kind,
                                     std::wstring_view tag_zh,
                                     std::wstring_view tag_en) {
                for (const auto& entry : list) {
                    SettingRow r{};
                    r.kind = RowKind::CustomScanRoot;
                    r.badge_text = std::wstring(TrZhEn(tag_zh, tag_en));
                    if (kind == os::DefenderExclusionKind::Path) {
                        r.title = ExtractFolderLeafName(entry);
                        r.subtitle = entry;
                        r.height_dip = kCardRowTallHeightDip;
                    } else {
                        r.title = entry;
                        r.height_dip = kCardRowCompactHeightDip;
                    }

                    InlineActionBtn del_btn{};
                    del_btn.icon = core::FluentIconGlyph::Delete;
                    del_btn.danger = true;
                    del_btn.enabled = !owner_->defender_op_busy_;
                    del_btn.on_click = [this, kind, entry](const RectI&) {
                        if (owner_) owner_->RemoveDefenderExclusionAsync(kind, entry);
                    };
                    r.buttons.push_back(std::move(del_btn));
                    rows_.push_back(std::move(r));
                }
            };
            add_excl_rows(adm.exclusion_paths, os::DefenderExclusionKind::Path, L"路径", L"Path");
            add_excl_rows(adm.exclusion_processes, os::DefenderExclusionKind::Process, L"进程", L"Process");
            add_excl_rows(adm.exclusion_extensions, os::DefenderExclusionKind::Extension, L"扩展名", L"Extension");
        }

        // --------------------------------------------------------------------
        // Group 4: Defender protection & scan settings
        // --------------------------------------------------------------------
        if (st.has_preferences) {
            const bool tamper_locked = st.tamper_protected;
            AddSectionHeader(
                std::wstring(TrZhEn(L"防护设置", L"Protection settings")),
                {},
                tamper_locked
                    ? std::wstring(TrZhEn(
                          L"核心保护受系统篡改防护锁定",
                          L"Core toggles are locked by Tamper Protection"))
                    : std::wstring{});

            // 1. Real-time protection (read-only when Tamper Protected)
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"实时保护", L"Real-time protection"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.toggle_on = !st.disable_realtime_monitoring;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"DisableRealtimeMonitoring",
                            on ? 0 : 1,
                            std::wstring(TrZhEn(L"实时保护", L"Real-time protection")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 2. Cloud-delivered protection (MAPSReporting: 0=Off, 1=Basic, 2=Advanced)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"云提供的保护", L"Cloud-delivered protection"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.segments = {
                    std::wstring(TrZhEn(L"关闭", L"Off")),
                    std::wstring(TrZhEn(L"基本", L"Basic")),
                    std::wstring(TrZhEn(L"高级", L"Advanced")),
                };
                r.active_segment = (st.maps_reporting <= 2) ? static_cast<size_t>(st.maps_reporting) : 2;
                r.on_segment_selected = [this](size_t idx) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"MAPSReporting",
                            static_cast<int32_t>(idx),
                            std::wstring(TrZhEn(L"云提供的保护", L"Cloud-delivered protection")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 3. Automatic sample submission
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"自动样本提交", L"Automatic sample submission"));
                r.height_dip = kCardRowCompactHeightDip;
                InlineActionBtn btn{};
                btn.label = std::wstring(format_samples_label(st.submit_samples_consent));
                btn.dropdown_chevron = true;
                btn.enabled = !tamper_locked && !owner_->defender_op_busy_;
                const uint8_t cur = st.submit_samples_consent;
                btn.on_click = [this, cur](const RectI& anchor_px) {
                    ShowDefenderSamplesConsentMenu(cur, anchor_px);
                };
                r.buttons.push_back(std::move(btn));
                rows_.push_back(std::move(r));
            }

            // 4. Behavior monitoring & Script/IOAV scanning
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"行为监视", L"Behavior monitoring"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.toggle_on = !st.disable_behavior_monitoring;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"DisableBehaviorMonitoring",
                            on ? 0 : 1,
                            std::wstring(TrZhEn(L"行为监视", L"Behavior monitoring")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"下载与脚本扫描", L"Downloads & script scanning"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !tamper_locked && !owner_->defender_op_busy_;
                r.toggle_on = !st.disable_ioav_protection;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"DisableIOAVProtection",
                            on ? 0 : 1,
                            std::wstring(TrZhEn(L"下载与脚本扫描", L"Downloads & script scanning")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 5. PUA Protection (0=Off, 1=Block, 2=Audit)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"潜在不受欢迎应用 (PUA)", L"Potentially unwanted apps"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !owner_->defender_op_busy_;
                r.segments = {
                    std::wstring(TrZhEn(L"关闭", L"Off")),
                    std::wstring(TrZhEn(L"阻止", L"Block")),
                    std::wstring(TrZhEn(L"审核", L"Audit")),
                };
                r.active_segment = (st.pua_protection <= 2) ? static_cast<size_t>(st.pua_protection) : 0;
                r.on_segment_selected = [this](size_t idx) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"PUAProtection",
                            static_cast<int32_t>(idx),
                            std::wstring(TrZhEn(L"PUA 防护", L"PUA protection")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 6. Controlled Folder Access (Ransomware protection: 0=Off, 1=Enabled, 2=Audit)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"受控文件夹访问", L"Controlled folder access"));
                r.subtitle = std::wstring(TrZhEn(L"勒索软件防护", L"Ransomware protection"));
                r.height_dip = kCardRowTallHeightDip;
                r.enabled = !owner_->defender_op_busy_;
                r.segments = {
                    std::wstring(TrZhEn(L"关闭", L"Off")),
                    std::wstring(TrZhEn(L"启用", L"Enabled")),
                    std::wstring(TrZhEn(L"审核", L"Audit")),
                };
                r.active_segment =
                    (st.controlled_folder_access <= 2) ? static_cast<size_t>(st.controlled_folder_access) : 0;
                r.on_segment_selected = [this](size_t idx) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"EnableControlledFolderAccess",
                            static_cast<int32_t>(idx),
                            std::wstring(TrZhEn(L"受控文件夹访问", L"Controlled folder access")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 7. Network Protection (0=Off, 1=Block, 2=Audit)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"网络防护", L"Network protection"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !owner_->defender_op_busy_;
                r.segments = {
                    std::wstring(TrZhEn(L"关闭", L"Off")),
                    std::wstring(TrZhEn(L"阻止", L"Block")),
                    std::wstring(TrZhEn(L"审核", L"Audit")),
                };
                r.active_segment =
                    (st.network_protection <= 2) ? static_cast<size_t>(st.network_protection) : 0;
                r.on_segment_selected = [this](size_t idx) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"EnableNetworkProtection",
                            static_cast<int32_t>(idx),
                            std::wstring(TrZhEn(L"网络防护", L"Network protection")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 8. Archive scanning
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"扫描压缩包", L"Scan archive files"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !owner_->defender_op_busy_;
                r.toggle_on = !st.disable_archive_scanning;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"DisableArchiveScanning",
                            on ? 0 : 1,
                            std::wstring(TrZhEn(L"扫描压缩包", L"Scan archive files")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 9. Removable drive scanning
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"扫描可移动驱动器", L"Scan removable drives"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !owner_->defender_op_busy_;
                r.toggle_on = !st.disable_removable_drive_scanning;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->SetDefenderPreferenceAsync(
                            L"DisableRemovableDriveScanning",
                            on ? 0 : 1,
                            std::wstring(TrZhEn(L"扫描可移动驱动器", L"Scan removable drives")));
                    }
                };
                rows_.push_back(std::move(r));
            }

            // 10. Scan CPU usage cap
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"扫描 CPU 占用上限", L"Max CPU usage during scan"));
                r.height_dip = kCardRowCompactHeightDip;
                InlineActionBtn btn{};
                btn.label = (st.scan_avg_cpu_load_factor == 0)
                    ? std::wstring(TrZhEn(L"无限制", L"Unlimited"))
                    : std::format(L"{}%", st.scan_avg_cpu_load_factor);
                btn.dropdown_chevron = true;
                btn.enabled = !owner_->defender_op_busy_;
                const uint8_t cur_cpu = st.scan_avg_cpu_load_factor;
                btn.on_click = [this, cur_cpu](const RectI& anchor_px) {
                    ShowDefenderCpuLoadMenu(cur_cpu, anchor_px);
                };
                r.buttons.push_back(std::move(btn));
                rows_.push_back(std::move(r));
            }
        }

        // --------------------------------------------------------------------
        // Group 5: Classic system security tools
        // --------------------------------------------------------------------
        {
            AddSectionHeader(std::wstring(TrZhEn(L"安全工具", L"Security tools")));
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"Windows Defender 防火墙", L"Windows Defender Firewall"));
            r.height_dip = kCardRowCompactHeightDip;
            InlineActionBtn fw_btn{};
            fw_btn.label = std::wstring(TrZhEn(L"打开防火墙", L"Open Firewall"));
            fw_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->LaunchWindowsFirewallCpl();
            };
            r.buttons.push_back(std::move(fw_btn));
            rows_.push_back(std::move(r));
        }
    }

    void ShowWuPauseDropdownMenu(const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        struct PausePreset {
            int32_t days;
            const wchar_t* zh;
            const wchar_t* en;
        };
        static constexpr std::array<PausePreset, 6> kPresets = {{
            {7,   L"7 天",   L"7 days"},
            {14,  L"14 天",  L"14 days"},
            {35,  L"35 天",  L"35 days"},
            {90,  L"90 天",  L"90 days"},
            {180, L"180 天", L"180 days"},
            {365, L"365 天", L"365 days"},
        }};

        std::vector<ui::PopupMenuItem> items;
        items.reserve(kPresets.size());
        auto alive = owner_->alive_token_;
        for (const auto& p : kPresets) {
            ui::PopupMenuItem item{};
            item.label = std::wstring(TrZhEn(p.zh, p.en));
            item.on_invoke = [this, alive, days = p.days]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                owner_->SetWindowsUpdatePauseAsync(days, false, false);
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = (std::max)(128.0f, ComputeDropdownMenuMinWidthDip(anchor_px));
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowWuDeferQualityDropdownMenu(int32_t current_days, const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        static constexpr std::array<int32_t, 5> kDays = {0, 7, 14, 21, 30};
        std::vector<ui::PopupMenuItem> items;
        items.reserve(kDays.size());
        auto alive = owner_->alive_token_;
        for (int32_t d : kDays) {
            ui::PopupMenuItem item{};
            item.label = (d == 0)
                ? std::wstring(TrZhEn(L"不延迟", L"None"))
                : (I18n::IsEnglish()
                       ? std::format(L"{} days", d)
                       : ZhUiStr(std::format(L"{} 天", d)));
            item.is_checked = (d == current_days);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, d]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                owner_->UpdateWuPolicyDraft([d](os::WindowsUpdatePolicyBatch& b) {
                    b.defer_quality_days = d;
                });
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = (std::max)(128.0f, ComputeDropdownMenuMinWidthDip(anchor_px));
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void BuildWindowsUpdateTab() {
        const auto& pol = owner_->wu_policy_;
        const auto& cat = owner_->wu_catalog_;
        const bool busy = owner_->wu_scanning_online_ || owner_->wu_installing_ || owner_->wu_op_busy_;
        const bool reboot_pending =
            (pol.pending_reboot != os::PendingUpdateRebootState::None) ||
            cat.wua_reboot_required ||
            !cat.pending_reboot_updates.empty();

        auto format_size = [](uint64_t bytes) -> std::wstring {
            if (bytes == 0) {
                return {};
            }
            if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
                return std::format(L"{:.2f} GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
            }
            if (bytes >= 1024ULL * 1024ULL) {
                return std::format(L"{:.1f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
            }
            return std::format(L"{} KB", (std::max<uint64_t>)(1ULL, bytes / 1024ULL));
        };

        auto format_cat_label = [](os::WindowsUpdateCategory c) -> std::wstring_view {
            switch (c) {
                case os::WindowsUpdateCategory::SecurityQuality:
                    return TrZhEn(L"安全与质量", L"Quality");
                case os::WindowsUpdateCategory::Driver:
                    return TrZhEn(L"驱动", L"Driver");
                case os::WindowsUpdateCategory::Feature:
                    return TrZhEn(L"功能", L"Feature");
                case os::WindowsUpdateCategory::Defender:
                    return L"Defender";
                case os::WindowsUpdateCategory::Other:
                default:
                    return TrZhEn(L"其他", L"Other");
            }
        };

        auto is_id_selected = [&](const std::wstring& uid) -> bool {
            return std::find(
                       owner_->wu_selected_ids_.begin(),
                       owner_->wu_selected_ids_.end(),
                       uid) != owner_->wu_selected_ids_.end();
        };

        // --------------------------------------------------------------------
        // Top Banner: Pending Reboot / Shutdown Commit
        // --------------------------------------------------------------------
        if (reboot_pending) {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"需要重启以完成更新", L"Restart required"));
            r.badge_text = std::wstring(TrZhEn(L"待重启", L"Pending"));
            if (!cat.pending_reboot_updates.empty()) {
                std::wstring joined;
                const size_t show_cnt = (std::min<size_t>)(cat.pending_reboot_updates.size(), 3u);
                for (size_t i = 0; i < show_cnt; ++i) {
                    if (i > 0) {
                        joined += I18n::IsEnglish() ? L", " : L"、";
                    }
                    const auto& item = cat.pending_reboot_updates[i];
                    joined += !item.kb_article.empty() ? item.kb_article : item.title;
                }
                if (cat.pending_reboot_updates.size() > show_cnt) {
                    joined += I18n::IsEnglish()
                        ? std::format(L" +{} more", cat.pending_reboot_updates.size() - show_cnt)
                        : std::format(L" 等 {} 项", cat.pending_reboot_updates.size());
                }
                r.subtitle = I18n::IsEnglish()
                    ? std::format(L"{} update(s) installed ({}) — restart to finish",
                                  cat.pending_reboot_updates.size(),
                                  joined)
                    : ZhUiStr(std::format(L"已安装 {} 项更新（{}），重启后生效",
                                          cat.pending_reboot_updates.size(),
                                          joined));
            }
            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
            r.exclude_from_unified_width = true;

            InlineActionBtn reboot_btn{};
            reboot_btn.label = std::wstring(TrZhEn(L"更新并重启", L"Update & restart"));
            reboot_btn.icon = core::FluentIconGlyph::Restart;
            reboot_btn.accent = true;
            reboot_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    owner_->active_modal_ = OverlayModalKind::WuRebootConfirm;
                    RequestFocus();
                    Invalidate();
                }
            };
            r.buttons.push_back(std::move(reboot_btn));

            InlineActionBtn shut_btn{};
            shut_btn.label = std::wstring(TrZhEn(L"更新并关机", L"Update & shut down"));
            shut_btn.icon = core::FluentIconGlyph::PowerButton;
            shut_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    owner_->active_modal_ = OverlayModalKind::WuShutdownConfirm;
                    RequestFocus();
                    Invalidate();
                }
            };
            r.buttons.push_back(std::move(shut_btn));

            rows_.push_back(std::move(r));
        }

        // --------------------------------------------------------------------
        // Group 1: Windows Update Status Overview
        // --------------------------------------------------------------------
        AddSectionHeader(std::wstring(TrZhEn(L"Windows 更新", L"Windows Update")));

        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.exclude_from_unified_width = true;

            const std::wstring ver_str = pol.os_display_version.empty()
                ? L"Windows 11"
                : std::format(L"Windows 11 {}", pol.os_display_version);
            r.title = pol.os_build.empty()
                ? ver_str
                : std::format(L"{} ({})", ver_str, pol.os_build);

            if (owner_->wu_installing_) {
                const auto& p = owner_->wu_install_progress_;
                if (p.phase == 1) {
                    r.badge_text = I18n::IsEnglish()
                        ? std::format(L"Downloading {}%", p.percent)
                        : ZhUiStr(std::format(L"下载中 {}%", p.percent));
                } else if (p.phase == 2) {
                    r.badge_text = I18n::IsEnglish()
                        ? std::format(L"Installing {}%", p.percent)
                        : ZhUiStr(std::format(L"安装中 {}%", p.percent));
                } else {
                    r.badge_text = std::wstring(TrZhEn(L"准备中...", L"Preparing..."));
                }
                r.progress_ratio = std::clamp(static_cast<float>(p.percent) / 100.0f, 0.02f, 1.0f);
                if (!p.current_title.empty()) {
                    r.subtitle = (p.total_count > 1)
                        ? std::format(L"({}/{}) {}", (std::max)(1, p.current_index), p.total_count, p.current_title)
                        : p.current_title;
                } else {
                    r.subtitle = owner_->wu_busy_label_.empty()
                        ? std::wstring(TrZhEn(L"正在下载并安装所选更新...", L"Downloading and installing selected updates..."))
                        : owner_->wu_busy_label_;
                }
            } else if (owner_->wu_scanning_online_) {
                r.badge_text = std::wstring(TrZhEn(L"检查中...", L"Checking..."));
            } else if (owner_->wu_loading_ && !owner_->wu_loaded_) {
                r.badge_text = std::wstring(TrZhEn(L"读取中", L"Loading"));
            } else if (!owner_->wu_busy_label_.empty()) {
                r.badge_text = std::wstring(TrZhEn(L"处理中", L"Working"));
                r.subtitle = owner_->wu_busy_label_;
            } else {
                if (pol.is_paused) {
                    r.badge_text = std::wstring(TrZhEn(L"已暂停", L"Paused"));
                    if (!pol.pause_expiry_local.empty()) {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Paused until {} ({}d left)", pol.pause_expiry_local, pol.pause_remaining_days)
                            : ZhUiStr(std::format(L"暂停至 {}（剩 {} 天）", pol.pause_expiry_local, pol.pause_remaining_days));
                    }
                } else {
                    if (!cat.pending_updates.empty()) {
                        r.badge_text = I18n::IsEnglish()
                            ? std::format(L"{} available", cat.pending_updates.size())
                            : ZhUiStr(std::format(L"{} 项可用", cat.pending_updates.size()));
                    } else if (reboot_pending) {
                        r.badge_text = std::wstring(TrZhEn(L"等待重启", L"Restart pending"));
                    } else {
                        r.badge_text = std::wstring(TrZhEn(L"已是最新", L"Up to date"));
                    }
                    if (!cat.last_search_local.empty()) {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Last checked: {}", cat.last_search_local)
                            : ZhUiStr(std::format(L"上次检查：{}", cat.last_search_local));
                    }
                }
            }

            r.height_dip = r.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

            if (owner_->wu_scanning_online_ || owner_->wu_installing_) {
                InlineActionBtn cancel_btn{};
                cancel_btn.label = std::wstring(TrZhEn(L"取消", L"Cancel"));
                cancel_btn.danger = true;
                cancel_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->CancelWindowsUpdateScanOrInstall();
                };
                r.buttons.push_back(std::move(cancel_btn));
            } else if (pol.is_paused) {
                InlineActionBtn resume_scan_btn{};
                resume_scan_btn.label = std::wstring(TrZhEn(L"恢复并检查", L"Resume & check"));
                resume_scan_btn.icon = core::FluentIconGlyph::Refresh;
                resume_scan_btn.accent = true;
                resume_scan_btn.enabled = !busy;
                resume_scan_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->SetWindowsUpdatePauseAsync(0, false, true);
                };
                r.buttons.push_back(std::move(resume_scan_btn));
            } else {
                InlineActionBtn check_btn{};
                check_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                check_btn.icon = core::FluentIconGlyph::Refresh;
                check_btn.accent = true;
                check_btn.enabled = !busy;
                check_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->RefreshWindowsUpdateSnapshotAsync(true);
                };
                r.buttons.push_back(std::move(check_btn));
            }

            rows_.push_back(std::move(r));
        }

        // --------------------------------------------------------------------
        // Group 2: Available Updates (Dedicated Section with Checkable Items)
        // --------------------------------------------------------------------
        if (!cat.pending_updates.empty()) {
            size_t selected_count = 0;
            bool all_selected_downloaded = true;
            bool has_driver = false;
            bool has_non_driver = false;
            for (const auto& u : cat.pending_updates) {
                if (is_id_selected(u.update_id)) {
                    ++selected_count;
                    if (!u.is_downloaded) {
                        all_selected_downloaded = false;
                    }
                }
                if (u.category == os::WindowsUpdateCategory::Driver) {
                    has_driver = true;
                } else {
                    has_non_driver = true;
                }
            }

            std::vector<InlineActionBtn> hdr_btns;
            if (cat.pending_updates.size() > 1 && has_driver && has_non_driver) {
                InlineActionBtn non_drv_btn{};
                non_drv_btn.label = std::wstring(TrZhEn(L"仅非驱动", L"Non-drivers"));
                non_drv_btn.enabled = !busy;
                non_drv_btn.on_click = [this](const RectI&) {
                    if (!owner_) return;
                    owner_->wu_selected_ids_.clear();
                    for (const auto& u : owner_->wu_catalog_.pending_updates) {
                        if (u.category != os::WindowsUpdateCategory::Driver) {
                            owner_->wu_selected_ids_.push_back(u.update_id);
                        }
                    }
                    RebuildRows();
                };
                hdr_btns.push_back(std::move(non_drv_btn));
            }

            if (cat.pending_updates.size() > 1) {
                const bool all_sel = (selected_count == cat.pending_updates.size());
                InlineActionBtn all_btn{};
                all_btn.label = all_sel
                    ? std::wstring(TrZhEn(L"全不选", L"Clear"))
                    : std::wstring(TrZhEn(L"全选", L"Select all"));
                all_btn.enabled = !busy;
                all_btn.on_click = [this, all_sel](const RectI&) {
                    if (!owner_) return;
                    owner_->wu_selected_ids_.clear();
                    if (!all_sel) {
                        for (const auto& u : owner_->wu_catalog_.pending_updates) {
                            owner_->wu_selected_ids_.push_back(u.update_id);
                        }
                    }
                    RebuildRows();
                };
                hdr_btns.push_back(std::move(all_btn));
            }

            const bool install_only = (selected_count > 0 && all_selected_downloaded);
            InlineActionBtn install_btn{};
            install_btn.label = install_only
                ? std::wstring(TrZhEn(L"安装", L"Install"))
                : std::wstring(TrZhEn(L"下载并安装", L"Download & install"));
            install_btn.icon = install_only
                ? core::FluentIconGlyph::WindowsUpdate
                : core::FluentIconGlyph::Download;
            install_btn.accent = true;
            install_btn.enabled = !busy && selected_count > 0;
            install_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->InstallSelectedWindowsUpdatesAsync();
            };
            hdr_btns.push_back(std::move(install_btn));

            AddSectionHeader(
                I18n::IsEnglish()
                    ? std::format(L"Available updates ({})", cat.pending_updates.size())
                    : ZhUiStr(std::format(L"可用更新 ({})", cat.pending_updates.size())),
                std::move(hdr_btns));

            for (const auto& item : cat.pending_updates) {
                const bool sel = is_id_selected(item.update_id);
                SettingRow ur{};
                ur.kind = RowKind::ActionPair;
                ur.title = item.title;
                ur.badge_text = std::wstring(format_cat_label(item.category));
                ur.checkable = true;
                ur.checked = sel;
                ur.enabled = !busy;
                ur.exclude_from_unified_width = true;
                ur.on_check = [this, uid = item.update_id](bool next_checked) {
                    if (!owner_) return;
                    auto& vec = owner_->wu_selected_ids_;
                    if (!next_checked) {
                        vec.erase(std::remove(vec.begin(), vec.end(), uid), vec.end());
                    } else if (std::find(vec.begin(), vec.end(), uid) == vec.end()) {
                        vec.push_back(uid);
                    }
                    RebuildRows();
                };

                std::wstring sub;
                if (!item.kb_article.empty()) {
                    sub += item.kb_article;
                }
                const std::wstring sz = format_size(item.max_download_bytes);
                if (!sz.empty()) {
                    if (!sub.empty()) sub += L" · ";
                    sub += sz;
                }
                if (item.is_downloaded) {
                    if (!sub.empty()) sub += L" · ";
                    sub += TrZhEn(L"已下载", L"Downloaded");
                }
                if (item.reboot_required) {
                    if (!sub.empty()) sub += L" · ";
                    sub += TrZhEn(L"需重启", L"Restart required");
                }
                ur.subtitle = std::move(sub);
                ur.height_dip = ur.subtitle.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                InlineActionBtn hide_btn{};
                hide_btn.label = std::wstring(TrZhEn(L"隐藏", L"Hide"));
                hide_btn.enabled = !busy;
                hide_btn.on_click = [this, uid = item.update_id](const RectI&) {
                    if (owner_) owner_->SetWindowsUpdateHiddenAsync(uid, true);
                };
                ur.buttons.push_back(std::move(hide_btn));

                rows_.push_back(std::move(ur));
            }
        }

        // --------------------------------------------------------------------
        // Group 3: Update Options (All Editions)
        // --------------------------------------------------------------------
        AddSectionHeader(std::wstring(TrZhEn(L"更新选项", L"Update options")));

        // Pause updates
        {
            SettingRow r{};
            r.title = std::wstring(TrZhEn(L"暂停更新", L"Pause updates"));
            r.exclude_from_unified_width = true;
            if (pol.is_paused) {
                r.kind = RowKind::ActionPair;
                r.height_dip = kCardRowTallHeightDip;
                r.subtitle = I18n::IsEnglish()
                    ? std::format(L"Until {} ({}d left)", pol.pause_expiry_local, pol.pause_remaining_days)
                    : ZhUiStr(std::format(L"至 {}（剩 {} 天）", pol.pause_expiry_local, pol.pause_remaining_days));

                InlineActionBtn pick_btn{};
                pick_btn.label = std::wstring(TrZhEn(L"重设", L"Change"));
                pick_btn.dropdown_chevron = true;
                pick_btn.enabled = !busy;
                pick_btn.on_click = [this](const RectI& anchor_px) {
                    ShowWuPauseDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(pick_btn));

                InlineActionBtn ext_btn{};
                ext_btn.label = std::wstring(TrZhEn(L"+35 天", L"+35d"));
                ext_btn.enabled = !busy;
                ext_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->SetWindowsUpdatePauseAsync(35, true, false);
                };
                r.buttons.push_back(std::move(ext_btn));

                InlineActionBtn res_btn{};
                res_btn.label = std::wstring(TrZhEn(L"恢复", L"Resume"));
                res_btn.accent = true;
                res_btn.enabled = !busy;
                res_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->SetWindowsUpdatePauseAsync(0, false, false);
                };
                r.buttons.push_back(std::move(res_btn));
            } else {
                r.kind = RowKind::Dropdown;
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn pick_btn{};
                pick_btn.label = std::wstring(TrZhEn(L"选择时长", L"Pause for..."));
                pick_btn.dropdown_chevron = true;
                pick_btn.min_width_dip = 128.0f;
                pick_btn.enabled = !busy;
                pick_btn.on_click = [this](const RectI& anchor_px) {
                    ShowWuPauseDropdownMenu(anchor_px);
                };
                r.buttons.push_back(std::move(pick_btn));
            }
            rows_.push_back(std::move(r));
        }

        // Active hours (click to open dual scroll-wheel picker)
        {
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"活跃时间", L"Active hours"));
            r.subtitle = std::wstring(TrZhEn(
                L"此期间不自动重启设备",
                L"Device won't restart automatically during these hours"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn time_btn{};
            time_btn.label = std::format(L"{:02d}:00 – {:02d}:00", pol.active_hours_start, pol.active_hours_end);
            time_btn.dropdown_chevron = true;
            time_btn.min_width_dip = 128.0f;
            time_btn.enabled = !busy;
            time_btn.on_click = [this, s = pol.active_hours_start, e = pol.active_hours_end](const RectI&) {
                OpenActiveHoursPickerModal(s, e);
            };
            r.buttons.push_back(std::move(time_btn));
            rows_.push_back(std::move(r));
        }

        // Toggle: Get latest updates as soon as available
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"尽早获取最新更新", L"Get latest updates as soon as available"));
            r.subtitle = std::wstring(TrZhEn(
                L"优先接收非安全功能与体验更新",
                L"Receive non-security feature updates earlier"));
            r.height_dip = kCardRowTallHeightDip;
            r.enabled = !busy;
            r.toggle_on = pol.continuous_innovation_opted_in;
            r.on_toggle = [this](bool on) {
                if (owner_) {
                    owner_->SetWindowsUpdateUxPrefAsync(
                        L"continuous_innovation",
                        on ? 1 : 0,
                        0);
                }
            };
            rows_.push_back(std::move(r));
        }

        // Toggle: Restart notifications
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"需要重启时通知", L"Notify when a restart is required"));
            r.height_dip = kCardRowCompactHeightDip;
            r.enabled = !busy;
            r.toggle_on = pol.restart_notifications_allowed;
            r.on_toggle = [this](bool on) {
                if (owner_) {
                    owner_->SetWindowsUpdateUxPrefAsync(
                        L"restart_notify",
                        on ? 1 : 0,
                        0);
                }
            };
            rows_.push_back(std::move(r));
        }

        // --------------------------------------------------------------------
        // Group 4: Update Policies (Pro / Enterprise / Education)
        // Staged locally and applied in a single UAC batch to avoid per-click elevation.
        // --------------------------------------------------------------------
        if (pol.is_pro_or_higher) {
            os::WindowsUpdatePolicyBatch eff{};
            if (owner_->wu_policy_draft_dirty_) {
                eff = owner_->wu_policy_draft_;
            } else {
                eff.au_options = (pol.au_options == 2 || pol.au_options == 3) ? pol.au_options : 0;
                eff.defer_quality_days = std::clamp(pol.defer_quality_days, 0, 30);
                eff.target_release_locked = pol.target_release_locked;
                eff.target_release_version = pol.target_release_version;
                eff.exclude_drivers = pol.exclude_drivers;
                eff.p2p_delivery_disabled = pol.p2p_delivery_disabled;
            }

            std::vector<InlineActionBtn> pol_hdr_btns;
            if (owner_->wu_policy_draft_dirty_) {
                InlineActionBtn discard_btn{};
                discard_btn.label = std::wstring(TrZhEn(L"撤销", L"Discard"));
                discard_btn.enabled = !busy;
                discard_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->DiscardWuPolicyDraft();
                };
                pol_hdr_btns.push_back(std::move(discard_btn));

                InlineActionBtn apply_btn{};
                apply_btn.label = std::wstring(TrZhEn(L"应用策略", L"Apply policies"));
                apply_btn.icon = core::FluentIconGlyph::ShieldAdmin;
                apply_btn.accent = true;
                apply_btn.enabled = !busy;
                apply_btn.on_click = [this](const RectI&) {
                    if (owner_) owner_->ApplyWindowsUpdatePolicyBatchAsync();
                };
                pol_hdr_btns.push_back(std::move(apply_btn));
            }
            AddSectionHeader(
                std::wstring(TrZhEn(L"更新策略", L"Update policies")),
                std::move(pol_hdr_btns));

            // Auto-update mode (0=Auto install/Default, 3=Download only, 2=Notify only)
            {
                SettingRow r{};
                r.kind = RowKind::Segmented;
                r.title = std::wstring(TrZhEn(L"自动更新模式", L"Auto-update mode"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !busy;
                r.segments = {
                    std::wstring(TrZhEn(L"自动安装", L"Auto install")),
                    std::wstring(TrZhEn(L"仅下载", L"Download")),
                    std::wstring(TrZhEn(L"仅通知", L"Notify")),
                };
                r.active_segment = (eff.au_options == 3) ? 1u : ((eff.au_options == 2) ? 2u : 0u);
                r.on_segment_selected = [this](size_t idx) {
                    if (!owner_) return;
                    const int32_t au_val = (idx == 1) ? 3 : ((idx == 2) ? 2 : 0);
                    owner_->UpdateWuPolicyDraft([au_val](os::WindowsUpdatePolicyBatch& b) {
                        b.au_options = au_val;
                    });
                };
                rows_.push_back(std::move(r));
            }

            // Defer quality updates (0..30 days)
            {
                SettingRow r{};
                r.kind = RowKind::Dropdown;
                r.title = std::wstring(TrZhEn(L"延迟质量更新", L"Defer quality updates"));
                r.height_dip = kCardRowCompactHeightDip;

                InlineActionBtn def_btn{};
                def_btn.label = (eff.defer_quality_days == 0)
                    ? std::wstring(TrZhEn(L"不延迟", L"None"))
                    : (I18n::IsEnglish()
                           ? std::format(L"{} days", eff.defer_quality_days)
                           : ZhUiStr(std::format(L"{} 天", eff.defer_quality_days)));
                def_btn.dropdown_chevron = true;
                def_btn.min_width_dip = 128.0f;
                def_btn.enabled = !busy;
                def_btn.on_click = [this, d = eff.defer_quality_days](const RectI& anchor_px) {
                    ShowWuDeferQualityDropdownMenu(d, anchor_px);
                };
                r.buttons.push_back(std::move(def_btn));
                rows_.push_back(std::move(r));
            }

            // TargetReleaseVersion lock
            {
                const std::wstring cur_ver = pol.os_display_version.empty()
                    ? L"24H2"
                    : pol.os_display_version;
                const std::wstring& locked_ver =
                    (eff.target_release_locked && !eff.target_release_version.empty())
                        ? eff.target_release_version
                        : cur_ver;
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = I18n::IsEnglish()
                    ? std::format(L"Lock feature version ({})", locked_ver)
                    : ZhUiStr(std::format(L"锁定功能版本 ({})", locked_ver));
                r.subtitle = std::wstring(TrZhEn(
                    L"继续接收安全更新，不跨年度大版本升级",
                    L"Keep security patches without annual feature upgrades"));
                r.height_dip = kCardRowTallHeightDip;
                r.enabled = !busy;
                r.toggle_on = eff.target_release_locked;
                r.on_toggle = [this, cur_ver](bool on) {
                    if (owner_) {
                        owner_->UpdateWuPolicyDraft([on, cur_ver](os::WindowsUpdatePolicyBatch& b) {
                            b.target_release_locked = on;
                            b.target_release_version = on ? cur_ver : std::wstring{};
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }

            // Exclude driver updates
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"排除驱动程序更新", L"Exclude driver updates"));
                r.height_dip = kCardRowCompactHeightDip;
                r.enabled = !busy;
                r.toggle_on = eff.exclude_drivers;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->UpdateWuPolicyDraft([on](os::WindowsUpdatePolicyBatch& b) {
                            b.exclude_drivers = on;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }

            // Disable Delivery Optimization P2P uploads
            {
                SettingRow r{};
                r.kind = RowKind::Toggle;
                r.title = std::wstring(TrZhEn(L"禁止 P2P 传递优化", L"Disable Delivery Optimization P2P"));
                r.subtitle = std::wstring(TrZhEn(
                    L"不向局域网或外网其他设备分发更新缓存",
                    L"Don't upload update cache to other PCs"));
                r.height_dip = kCardRowTallHeightDip;
                r.enabled = !busy;
                r.toggle_on = eff.p2p_delivery_disabled;
                r.on_toggle = [this](bool on) {
                    if (owner_) {
                        owner_->UpdateWuPolicyDraft([on](os::WindowsUpdatePolicyBatch& b) {
                            b.p2p_delivery_disabled = on;
                        });
                    }
                };
                rows_.push_back(std::move(r));
            }
        }

        // --------------------------------------------------------------------
        // Group 5: History & Management (Collapsible Disclosures)
        // --------------------------------------------------------------------
        AddSectionHeader(std::wstring(TrZhEn(L"记录与管理", L"History & management")));

        // Disclosure: Uninstall updates
        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"卸载更新", L"Uninstall updates"));
            r.badge_text = owner_->wu_uninstallable_.empty()
                ? std::wstring(TrZhEn(L"无", L"None"))
                : (I18n::IsEnglish()
                       ? std::format(L"{}", owner_->wu_uninstallable_.size())
                       : ZhUiStr(std::format(L"{} 项", owner_->wu_uninstallable_.size())));
            r.toggle_on = owner_->wu_show_uninstall_;
            r.height_dip = kCardRowCompactHeightDip;
            r.on_toggle = [this](bool next_val) {
                if (owner_) {
                    owner_->wu_show_uninstall_ = next_val;
                    RebuildRows();
                }
            };
            rows_.push_back(std::move(r));

            if (owner_->wu_show_uninstall_) {
                if (owner_->wu_uninstallable_.empty()) {
                    SettingRow empty{};
                    empty.kind = RowKind::EmptyHint;
                    empty.is_child_row = true;
                    empty.title = std::wstring(TrZhEn(
                        L"当前没有可卸载的更新",
                        L"No uninstallable updates found"));
                    empty.height_dip = kCardRowCompactHeightDip;
                    rows_.push_back(std::move(empty));
                } else {
                    for (const auto& kb : owner_->wu_uninstallable_) {
                        SettingRow kr{};
                        kr.kind = RowKind::ActionPair;
                        kr.is_child_row = true;
                        kr.exclude_from_unified_width = true;
                        kr.title = kb.title;
                        if (!kb.kb_digits.empty()) {
                            kr.badge_text = L"KB" + kb.kb_digits;
                        }
                        kr.subtitle = kb.install_date_local.empty()
                            ? kb.package_identity
                            : kb.install_date_local;
                        kr.height_dip = kCardRowTallHeightDip;

                        InlineActionBtn uninst_btn{};
                        uninst_btn.label = std::wstring(TrZhEn(L"卸载", L"Uninstall"));
                        uninst_btn.icon = core::FluentIconGlyph::Delete;
                        uninst_btn.danger = true;
                        uninst_btn.enabled = !busy;
                        uninst_btn.on_click = [this, item = kb](const RectI&) {
                            if (owner_) {
                                owner_->wu_pending_uninstall_item_ = item;
                                owner_->active_modal_ = OverlayModalKind::WuUninstallConfirm;
                                RequestFocus();
                                Invalidate();
                            }
                        };
                        kr.buttons.push_back(std::move(uninst_btn));
                        rows_.push_back(std::move(kr));
                    }
                }
            }
        }

        // Disclosure: Update history
        {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"更新历史记录", L"Update history"));
            r.badge_text = cat.recent_history.empty()
                ? std::wstring(TrZhEn(L"无", L"None"))
                : (I18n::IsEnglish()
                       ? std::format(L"{}", cat.recent_history.size())
                       : ZhUiStr(std::format(L"{} 项", cat.recent_history.size())));
            r.toggle_on = owner_->wu_show_history_;
            r.height_dip = kCardRowCompactHeightDip;
            r.on_toggle = [this](bool next_val) {
                if (owner_) {
                    owner_->wu_show_history_ = next_val;
                    RebuildRows();
                }
            };
            rows_.push_back(std::move(r));

            if (owner_->wu_show_history_) {
                if (cat.recent_history.empty()) {
                    SettingRow empty{};
                    empty.kind = RowKind::EmptyHint;
                    empty.is_child_row = true;
                    empty.title = std::wstring(TrZhEn(L"暂无更新记录", L"No update history"));
                    empty.height_dip = kCardRowCompactHeightDip;
                    rows_.push_back(std::move(empty));
                } else {
                    for (const auto& h : cat.recent_history) {
                        SettingRow hr{};
                        hr.kind = RowKind::ActionPair;
                        hr.is_child_row = true;
                        hr.title = h.title;
                        hr.subtitle = h.date_local;
                        if (h.operation == 2) {
                            hr.badge_text = std::wstring(TrZhEn(L"已卸载", L"Uninstalled"));
                        } else if (h.result_code == 2 || h.result_code == 3) {
                            hr.badge_text = std::wstring(TrZhEn(L"成功", L"Succeeded"));
                        } else if (h.result_code == 4) {
                            hr.badge_text = std::wstring(TrZhEn(L"失败", L"Failed"));
                        } else if (h.result_code == 5) {
                            hr.badge_text = std::wstring(TrZhEn(L"已取消", L"Aborted"));
                        } else if (h.result_code == 1 && os::IsPendingRebootWuHResult(h.hresult)) {
                            hr.badge_text = std::wstring(TrZhEn(L"待重启", L"Pending restart"));
                        } else {
                            hr.badge_text = std::wstring(TrZhEn(L"进行中", L"In progress"));
                        }
                        hr.height_dip = h.date_local.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;
                        rows_.push_back(std::move(hr));
                    }
                }
            }
        }

        // Disclosure: Hidden updates (only shown when present)
        if (!cat.hidden_updates.empty()) {
            SettingRow r{};
            r.kind = RowKind::Disclosure;
            r.title = std::wstring(TrZhEn(L"已隐藏的更新", L"Hidden updates"));
            r.badge_text = I18n::IsEnglish()
                ? std::format(L"{}", cat.hidden_updates.size())
                : ZhUiStr(std::format(L"{} 项", cat.hidden_updates.size()));
            r.toggle_on = owner_->wu_show_hidden_;
            r.height_dip = kCardRowCompactHeightDip;
            r.on_toggle = [this](bool next_val) {
                if (owner_) {
                    owner_->wu_show_hidden_ = next_val;
                    RebuildRows();
                }
            };
            rows_.push_back(std::move(r));

            if (owner_->wu_show_hidden_) {
                for (const auto& h : cat.hidden_updates) {
                    SettingRow hr{};
                    hr.kind = RowKind::ActionPair;
                    hr.is_child_row = true;
                    hr.exclude_from_unified_width = true;
                    hr.title = h.title;
                    hr.badge_text = std::wstring(format_cat_label(h.category));
                    hr.subtitle = h.kb_article;
                    hr.height_dip = h.kb_article.empty() ? kCardRowCompactHeightDip : kCardRowTallHeightDip;

                    InlineActionBtn unhide_btn{};
                    unhide_btn.label = std::wstring(TrZhEn(L"取消隐藏", L"Unhide"));
                    unhide_btn.enabled = !busy;
                    unhide_btn.on_click = [this, uid = h.update_id](const RectI&) {
                        if (owner_) owner_->SetWindowsUpdateHiddenAsync(uid, false);
                    };
                    hr.buttons.push_back(std::move(unhide_btn));
                    rows_.push_back(std::move(hr));
                }
            }
        }
    }

    void BuildSystemTab(const core::AppConfig& app_cfg) {
        if (!owner_->system_power_snapshots_loaded_) {
            owner_->RefreshSystemAndPowerSnapshots();
        }

        const auto& pwr = owner_->power_snapshot_;

        // Group 1: Power & sleep
        AddSectionHeader(std::wstring(TrZhEn(L"电源与睡眠", L"Power & sleep")));

        // Power Mode & Timeouts:
        // With battery: unified 2-column matrix ("使用电池"/"接通电源") for Power Mode (when AC/DC split supported),
        // Screen Off, and Sleep so all dropdown buttons share identical widths and alignment.
        // Without battery: aligned standard Dropdown rows matching other settings cards.
        {
            const std::wstring battery_lbl(TrZhEn(L"使用电池", L"On battery"));
            const std::wstring plugged_lbl(TrZhEn(L"接通电源", L"Plugged in"));
            const std::wstring power_mode_lbl(TrZhEn(L"电源模式", L"Power mode"));
            const std::wstring screen_lbl(TrZhEn(L"在以下时间后关闭屏幕", L"Turn off screen after"));
            const std::wstring sleep_lbl(TrZhEn(L"在以下时间后进入睡眠", L"Put device to sleep after"));

            auto make_mode_click = [this](os::PowerPerformanceMode current_mode, bool on_battery) {
                return [this, current_mode, on_battery](const RectI& anchor_px) {
                    ShowPowerModeDropdownMenu(
                        current_mode,
                        anchor_px,
                        [this, on_battery](os::PowerPerformanceMode target_mode) {
                            if (!owner_) return;
                            if (!os::SetPowerPerformanceModeForSource(on_battery, target_mode)) {
                                owner_->ShowToastWarning(std::wstring(TrZhEn(
                                    L"电源模式切换失败",
                                    L"Failed to change power mode")));
                            }
                            owner_->RefreshSystemAndPowerSnapshots();
                            RebuildRows();
                        });
                };
            };

            auto make_timeout_click = [this](uint32_t current_sec, bool is_sleep, bool on_battery) {
                return [this, current_sec, is_sleep, on_battery](const RectI& anchor_px) {
                    ShowPowerTimeoutDropdownMenu(
                        current_sec,
                        anchor_px,
                        [this, is_sleep, on_battery](uint32_t sec) {
                            if (!owner_) return;
                            const bool ok = is_sleep
                                ? os::SetSleepTimeoutSeconds(on_battery, sec)
                                : os::SetScreenTimeoutSeconds(on_battery, sec);
                            if (!ok) {
                                owner_->ShowToastWarning(std::wstring(TrZhEn(
                                    L"电源超时设置更新失败",
                                    L"Failed to update power timeout setting")));
                            }
                            owner_->RefreshSystemAndPowerSnapshots();
                            RebuildRows();
                        });
                };
            };

            if (pwr.has_battery) {
                if (pwr.overlay_supported && !pwr.split_mode_supported) {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.title = power_mode_lbl;
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = FormatPowerPerformanceModeLabel(pwr.mode);
                    combo.dropdown_chevron = true;
                    combo.min_width_dip = 128.0f;
                    combo.on_click = make_mode_click(pwr.mode, false);
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                }

                SettingRow grid_row{};
                grid_row.kind = RowKind::PowerTimeoutGrid;

                auto make_mode_cell = [&](std::wstring group_label,
                                          std::wstring label,
                                          core::FluentIconGlyph icon,
                                          os::PowerPerformanceMode current_mode,
                                          bool on_battery) -> TimeoutGridCell {
                    TimeoutGridCell cell{};
                    cell.group_label = std::move(group_label);
                    cell.label = std::move(label);
                    cell.value_label = FormatPowerPerformanceModeLabel(current_mode);
                    cell.group_icon = icon;
                    cell.on_click = make_mode_click(current_mode, on_battery);
                    return cell;
                };

                auto make_timeout_cell = [&](std::wstring group_label,
                                             std::wstring label,
                                             core::FluentIconGlyph icon,
                                             uint32_t current_sec,
                                             bool is_sleep,
                                             bool on_battery) -> TimeoutGridCell {
                    TimeoutGridCell cell{};
                    cell.group_label = std::move(group_label);
                    cell.label = std::move(label);
                    cell.value_label = FormatTimeoutSecondsLabel(current_sec);
                    cell.group_icon = icon;
                    cell.on_click = make_timeout_click(current_sec, is_sleep, on_battery);
                    return cell;
                };

                if (pwr.overlay_supported && pwr.split_mode_supported) {
                    grid_row.grid_cells.push_back(make_mode_cell(
                        battery_lbl, power_mode_lbl, core::FluentIconGlyph::MobBattery10,
                        pwr.dc_mode, true));
                    grid_row.grid_cells.push_back(make_mode_cell(
                        plugged_lbl, power_mode_lbl, core::FluentIconGlyph::LightningBolt,
                        pwr.ac_mode, false));
                }
                grid_row.grid_cells.push_back(make_timeout_cell(
                    battery_lbl, screen_lbl, core::FluentIconGlyph::MobBattery10,
                    pwr.dc_screen_timeout_sec, false, true));
                grid_row.grid_cells.push_back(make_timeout_cell(
                    plugged_lbl, screen_lbl, core::FluentIconGlyph::LightningBolt,
                    pwr.ac_screen_timeout_sec, false, false));
                grid_row.grid_cells.push_back(make_timeout_cell(
                    battery_lbl, sleep_lbl, core::FluentIconGlyph::MobBattery10,
                    pwr.dc_sleep_timeout_sec, true, true));
                grid_row.grid_cells.push_back(make_timeout_cell(
                    plugged_lbl, sleep_lbl, core::FluentIconGlyph::LightningBolt,
                    pwr.ac_sleep_timeout_sec, true, false));

                rows_.push_back(std::move(grid_row));
            } else {
                if (pwr.overlay_supported) {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.title = power_mode_lbl;
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = FormatPowerPerformanceModeLabel(pwr.ac_mode);
                    combo.dropdown_chevron = true;
                    combo.min_width_dip = 140.0f;
                    combo.on_click = make_mode_click(pwr.ac_mode, false);
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                }

                auto add_ac_timeout_row = [&](const std::wstring& title,
                                              uint32_t current_sec,
                                              bool is_sleep) {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.title = title;
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = FormatTimeoutSecondsLabel(current_sec);
                    combo.dropdown_chevron = true;
                    combo.min_width_dip = 140.0f;
                    combo.on_click = make_timeout_click(current_sec, is_sleep, false);
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                };

                add_ac_timeout_row(screen_lbl, pwr.ac_screen_timeout_sec, false);
                add_ac_timeout_row(sleep_lbl, pwr.ac_sleep_timeout_sec, true);
            }
        }

        // Group 2: Language & Windows Input
        {
            std::vector<InlineActionBtn> lang_hdr_btns;
            InlineActionBtn add_kbd_btn{};
            add_kbd_btn.label = std::wstring(TrZhEn(L"添加输入法", L"Add input method"));
            add_kbd_btn.icon = core::FluentIconGlyph::Add;
            add_kbd_btn.on_click = [this](const RectI& anchor_px) {
                ShowAddInputProfileMenu(anchor_px);
            };
            lang_hdr_btns.push_back(std::move(add_kbd_btn));

            AddSectionHeader(
                std::wstring(TrZhEn(L"语言与输入", L"Language & input")),
                std::move(lang_hdr_btns));
        }

        // 1. LiteShell Display Language (zh-CN / zh-TW / en-US)
        {
            SettingRow r{};
            r.kind = RowKind::Segmented;
            r.title = std::wstring(TrZhEn(L"LiteShell 显示语言", L"LiteShell display language"));
            r.height_dip = kCardRowCompactHeightDip;
            r.segments = {L"简体中文", L"繁體中文", L"English"};
            const Language cur_lang = ParseLanguageCode(app_cfg.general.language);
            r.active_segment = (cur_lang == Language::ZhTW) ? 1 : ((cur_lang == Language::EnUS) ? 2 : 0);
            r.on_segment_selected = [this](size_t idx) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.general.language = (idx == 1) ? "zh-TW" : ((idx == 2) ? "en-US" : "zh-CN");
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // 2. Collapsible Windows Input Methods & Keyboards list
        {
            const auto& inp = owner_->input_snapshot_;
            {
                SettingRow r{};
                r.kind = RowKind::Disclosure;
                r.title = std::wstring(TrZhEn(L"已启用输入法与键盘", L"Enabled input methods"));
                r.subtitle = FormatInputProfilesSummary(inp);
                r.toggle_on = input_profiles_expanded_;
                r.height_dip = kCardRowTallHeightDip;
                r.on_toggle = [this](bool next_val) {
                    input_profiles_expanded_ = next_val;
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            if (input_profiles_expanded_) {
                if (inp.enabled_profiles.empty()) {
                    SettingRow empty{};
                    empty.kind = RowKind::EmptyHint;
                    empty.is_child_row = true;
                    empty.title = std::wstring(TrZhEn(
                        L"未检测到已启用的输入法或键盘",
                        L"No active input methods or keyboards found"));
                    empty.height_dip = kCardRowCompactHeightDip;
                    rows_.push_back(std::move(empty));
                } else {
                    const bool can_remove = inp.enabled_profiles.size() > 1u;
                    for (const auto& prof : inp.enabled_profiles) {
                        SettingRow pr{};
                        pr.kind = RowKind::ActionPair;
                        pr.is_child_row = true;
                        pr.exclude_from_unified_width = true;
                        pr.title = prof.display_name;
                        pr.subtitle = prof.language_name;
                        if (prof.is_default) {
                            pr.badge_text = std::wstring(TrZhEn(L"默认", L"Default"));
                        }
                        pr.height_dip = kCardRowTallHeightDip;

                        const std::wstring tip_id = prof.id;
                        const std::wstring tip_name = prof.display_name;

                        if (!prof.is_default) {
                            InlineActionBtn def_btn{};
                            def_btn.label = std::wstring(TrZhEn(L"设为默认", L"Set default"));
                            def_btn.on_click = [this, tip_id, tip_name](const RectI&) {
                                if (!owner_) return;
                                if (os::SetDefaultInputProfile(tip_id)) {
                                    owner_->RefreshInputSnapshot();
                                    owner_->ShowToastInfo(I18n::IsEnglish()
                                        ? std::format(L"Default input set to {}", tip_name)
                                        : ZhUiStr(std::format(L"已将 {} 设为默认输入法", tip_name)));
                                } else {
                                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                                        L"设置默认输入法失败", L"Failed to set default input")));
                                }
                            };
                            pr.buttons.push_back(std::move(def_btn));
                        }

                        if (can_remove) {
                            InlineActionBtn rm_btn{};
                            rm_btn.label = std::wstring(TrZhEn(L"移除", L"Remove"));
                            rm_btn.danger = true;
                            rm_btn.on_click = [this, tip_id, tip_name](const RectI&) {
                                if (!owner_) return;
                                if (os::RemoveInputProfile(tip_id)) {
                                    owner_->RefreshInputSnapshot();
                                    owner_->ShowToastInfo(I18n::IsEnglish()
                                        ? std::format(L"Removed {}", tip_name)
                                        : ZhUiStr(std::format(L"已移除 {}", tip_name)));
                                } else {
                                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                                        L"移除失败，至少需要保留一个输入法",
                                        L"Cannot remove the last remaining input method")));
                                }
                            };
                            pr.buttons.push_back(std::move(rm_btn));
                        }

                        rows_.push_back(std::move(pr));
                    }
                }
            }

            // 3. Collapsible Advanced Input Options
            {
                SettingRow r{};
                r.kind = RowKind::Disclosure;
                r.title = std::wstring(TrZhEn(L"高级输入选项", L"Advanced input options"));
                r.toggle_on = input_advanced_expanded_;
                r.height_dip = kCardRowCompactHeightDip;
                r.on_toggle = [this](bool next_val) {
                    input_advanced_expanded_ = next_val;
                    RebuildRows();
                };
                rows_.push_back(std::move(r));
            }

            if (input_advanced_expanded_) {
                {
                    SettingRow r{};
                    r.kind = RowKind::Dropdown;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(L"新建窗口默认输入法", L"Default input for new windows"));
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn combo{};
                    combo.label = FormatInputOverrideLabel(inp);
                    combo.dropdown_chevron = true;
                    combo.on_click = [this](const RectI& anchor_px) {
                        ShowInputOverrideDropdownMenu(anchor_px);
                    };
                    r.buttons.push_back(std::move(combo));
                    rows_.push_back(std::move(r));
                }

                {
                    SettingRow r{};
                    r.kind = RowKind::Toggle;
                    r.is_child_row = true;
                    r.title = std::wstring(TrZhEn(
                        L"各应用窗口独立记忆输入法",
                        L"Separate input method per app window"));
                    r.toggle_on = inp.per_app_input_method;
                    r.height_dip = kCardRowCompactHeightDip;
                    r.on_toggle = [this](bool next_val) {
                        if (!owner_) return;
                        if (os::SetPerAppInputMethod(next_val)) {
                            owner_->RefreshInputSnapshot();
                        } else {
                            owner_->ShowToastWarning(std::wstring(TrZhEn(
                                L"更新窗口独立输入法设置失败",
                                L"Failed to update per-app input method setting")));
                        }
                    };
                    rows_.push_back(std::move(r));
                }

                {
                    SettingRow r{};
                    r.kind = RowKind::ActionPair;
                    r.is_child_row = true;
                    r.exclude_from_unified_width = true;
                    r.title = std::wstring(TrZhEn(L"系统输入设置", L"System input dialogs"));
                    r.height_dip = kCardRowCompactHeightDip;

                    InlineActionBtn adv_keys_btn{};
                    adv_keys_btn.label = std::wstring(TrZhEn(L"切换快捷键", L"Input hotkeys"));
                    adv_keys_btn.on_click = [](const RectI&) {
                        os::LaunchAdvancedKeySettings();
                    };
                    r.buttons.push_back(std::move(adv_keys_btn));

                    InlineActionBtn region_btn{};
                    region_btn.label = std::wstring(TrZhEn(L"区域与格式", L"Region & format"));
                    region_btn.on_click = [](const RectI&) {
                        os::LaunchRegionSettings();
                    };
                    r.buttons.push_back(std::move(region_btn));

                    rows_.push_back(std::move(r));
                }
            }

            // 4. Collapsible Microsoft Pinyin Settings (only when Pinyin is enabled)
            const auto& chs = inp.chs_ime;
            if (chs.pinyin_enabled) {
                auto add_chs_toggle = [this](
                    std::wstring title,
                    bool current_val,
                    const wchar_t* reg_name) {
                    SettingRow r{};
                    r.kind = RowKind::Toggle;
                    r.is_child_row = true;
                    r.title = std::move(title);
                    r.toggle_on = current_val;
                    r.height_dip = kCardRowCompactHeightDip;
                    r.on_toggle = [this, reg_name](bool next_val) {
                        if (!owner_) return;
                        if (os::SetChsImeDwordSetting(reg_name, next_val ? 1u : 0u)) {
                            owner_->RefreshInputSnapshot();
                        } else {
                            owner_->ShowToastWarning(std::wstring(TrZhEn(
                                L"保存微软拼音设置失败", L"Failed to save Microsoft Pinyin setting")));
                        }
                    };
                    rows_.push_back(std::move(r));
                };

                {
                    SettingRow r{};
                    r.kind = RowKind::Disclosure;
                    r.title = std::wstring(TrZhEn(L"微软拼音", L"Microsoft Pinyin"));
                    r.toggle_on = input_pinyin_expanded_;
                    r.height_dip = kCardRowCompactHeightDip;
                    r.on_toggle = [this](bool next_val) {
                        input_pinyin_expanded_ = next_val;
                        RebuildRows();
                    };
                    rows_.push_back(std::move(r));
                }

                if (input_pinyin_expanded_) {
                    // Default mode (Chinese / English)
                    {
                        SettingRow r{};
                        r.kind = RowKind::Segmented;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"默认输入模式", L"Default input mode"));
                        r.height_dip = kCardRowCompactHeightDip;
                        r.segments = {
                            std::wstring(TrZhEn(L"中文", L"Chinese")),
                            std::wstring(TrZhEn(L"英文", L"English")),
                        };
                        r.active_segment = chs.default_english_mode ? 1u : 0u;
                        r.on_segment_selected = [this](size_t idx) {
                            if (!owner_) return;
                            if (os::SetChsImeDwordSetting(L"Default Mode", idx == 1u ? 1u : 0u)) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    }

                    // Chinese/English switch key (Shift / Ctrl / None)
                    {
                        SettingRow r{};
                        r.kind = RowKind::Segmented;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"中/英文切换键", L"Chinese/English toggle key"));
                        r.height_dip = kCardRowCompactHeightDip;
                        r.segments = {
                            L"Shift",
                            L"Ctrl",
                            std::wstring(TrZhEn(L"无", L"None")),
                        };
                        r.active_segment = static_cast<size_t>(chs.english_switch_key);
                        r.on_segment_selected = [this](size_t idx) {
                            if (!owner_) return;
                            if (os::SetChsImeDwordSetting(
                                    L"English Switch Key", static_cast<uint32_t>(idx))) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    }

                    // Default character width (Half-width / Full-width)
                    {
                        SettingRow r{};
                        r.kind = RowKind::Segmented;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"默认字符宽度", L"Default character width"));
                        r.height_dip = kCardRowCompactHeightDip;
                        r.segments = {
                            std::wstring(TrZhEn(L"半角", L"Half-width")),
                            std::wstring(TrZhEn(L"全角", L"Full-width")),
                        };
                        r.active_segment = chs.half_width_by_default ? 0u : 1u;
                        r.on_segment_selected = [this](size_t idx) {
                            if (!owner_) return;
                            // HalfWidthInputModeByDefault: 1=Half-width, 0=Full-width
                            if (os::SetChsImeDwordSetting(
                                    L"HalfWidthInputModeByDefault", idx == 0u ? 1u : 0u)) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    }

                    // Full/Half-width hotkey (Shift+Space)
                    add_chs_toggle(
                        std::wstring(TrZhEn(
                            L"Shift + 空格 切换全/半角",
                            L"Shift + Space toggles full/half-width")),
                        chs.full_half_width_switch_key,
                        L"EnableFullHalfWidthSwitchKey");

                    // Default punctuation in Chinese mode
                    {
                        SettingRow r{};
                        r.kind = RowKind::Segmented;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"中文模式默认标点", L"Default punctuation (Chinese)"));
                        r.height_dip = kCardRowCompactHeightDip;
                        r.segments = {
                            std::wstring(TrZhEn(L"中文", L"Chinese")),
                            std::wstring(TrZhEn(L"英文", L"English")),
                        };
                        r.active_segment = chs.english_punctuation_in_chinese ? 1u : 0u;
                        r.on_segment_selected = [this](size_t idx) {
                            if (!owner_) return;
                            if (os::SetChsImeDwordSetting(
                                    L"UseEnglishPunctuationsInChineseInputMode", idx == 1u ? 1u : 0u)) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    }

                    // Chinese/English punctuation toggle hotkey (Ctrl+.)
                    add_chs_toggle(
                        std::wstring(TrZhEn(
                            L"Ctrl + . 切换中/英文标点",
                            L"Ctrl + . toggles punctuation")),
                        chs.punctuation_switch_key,
                        L"EnableChineseEnglishPunctuationSwitch");

                    // Simplified / Traditional output
                    {
                        SettingRow r{};
                        r.kind = RowKind::Segmented;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"简繁体输出", L"Simplified / Traditional"));
                        r.height_dip = kCardRowCompactHeightDip;
                        r.segments = {
                            std::wstring(TrZhEn(L"简体", L"Simplified")),
                            std::wstring(TrZhEn(L"繁体", L"Traditional")),
                        };
                        r.active_segment = chs.traditional_output ? 1u : 0u;
                        r.on_segment_selected = [this](size_t idx) {
                            if (!owner_) return;
                            if (os::SetChsImeDwordSetting(L"Output CharSet", idx == 1u ? 1u : 0u)) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    }

                    // Simplified/Traditional hotkey (Ctrl+Shift+F)
                    add_chs_toggle(
                        std::wstring(TrZhEn(
                            L"Ctrl + Shift + F 切换简/繁体",
                            L"Ctrl + Shift + F toggles Simp/Trad")),
                        chs.simp_trad_switch_key,
                        L"EnableSimplifiedTraditionalOutputSwitch");

                    // Full Pinyin vs Double Pinyin
                    {
                        SettingRow r{};
                        r.kind = RowKind::Segmented;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"拼音模式", L"Pinyin mode"));
                        r.height_dip = kCardRowCompactHeightDip;
                        r.segments = {
                            std::wstring(TrZhEn(L"全拼", L"Full Pinyin")),
                            std::wstring(TrZhEn(L"双拼", L"Double Pinyin")),
                        };
                        r.active_segment = chs.double_pinyin_enabled ? 1u : 0u;
                        r.on_segment_selected = [this](size_t idx) {
                            if (!owner_) return;
                            if (os::SetChsImeDwordSetting(L"Enable Double Pinyin", idx == 1u ? 1u : 0u)) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    }

                    if (chs.double_pinyin_enabled) {
                        SettingRow r{};
                        r.kind = RowKind::Dropdown;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"双拼方案", L"Double Pinyin scheme"));
                        r.height_dip = kCardRowCompactHeightDip;

                        InlineActionBtn combo{};
                        combo.label = std::wstring(FormatDoublePinyinSchemeLabel(chs.double_pinyin_scheme));
                        combo.dropdown_chevron = true;
                        combo.on_click = [this](const RectI& anchor_px) {
                            ShowDoublePinyinSchemeDropdownMenu(anchor_px);
                        };
                        r.buttons.push_back(std::move(combo));
                        rows_.push_back(std::move(r));
                    }

                    // Candidate count (3..9)
                    {
                        SettingRow r{};
                        r.kind = RowKind::Dropdown;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"候选词数量", L"Candidate count"));
                        r.height_dip = kCardRowCompactHeightDip;

                        InlineActionBtn combo{};
                        combo.label = I18n::IsEnglish()
                            ? std::format(L"{}", chs.pinyin_max_candidates)
                            : ZhUiStr(std::format(L"{} 个", chs.pinyin_max_candidates));
                        combo.dropdown_chevron = true;
                        combo.on_click = [this](const RectI& anchor_px) {
                            ShowChsMaxCandidatesDropdownMenu(false, anchor_px);
                        };
                        r.buttons.push_back(std::move(combo));
                        rows_.push_back(std::move(r));
                    }

                    add_chs_toggle(
                        std::wstring(TrZhEn(L"模糊拼音", L"Fuzzy Pinyin")),
                        chs.fuzzy_pinyin_enabled,
                        L"Enable Fuzzy Input");

                    add_chs_toggle(
                        std::wstring(TrZhEn(L"云候选词", L"Cloud suggestions")),
                        chs.cloud_candidate_enabled,
                        L"Enable Cloud Candidate");

                    add_chs_toggle(
                        std::wstring(TrZhEn(L"动态词频调整", L"Dynamic candidate ranking")),
                        chs.dynamic_ranking_enabled,
                        L"Enable Dynamic Candidate Ranking");

                    add_chs_toggle(
                        std::wstring(TrZhEn(L"自动学习新词", L"Learn typed words")),
                        chs.self_learning_enabled,
                        L"Enable Self-learning");

                    add_chs_toggle(
                        std::wstring(TrZhEn(L"拼音自动纠错", L"Auto-correct Pinyin")),
                        chs.auto_correction_enabled,
                        L"Enable Auto Correction");
                }
            }

            // 5. Collapsible Microsoft Wubi Settings (only when Wubi is enabled)
            if (chs.wubi_enabled) {
                {
                    SettingRow r{};
                    r.kind = RowKind::Disclosure;
                    r.title = std::wstring(TrZhEn(L"微软五笔", L"Microsoft Wubi"));
                    r.toggle_on = input_wubi_expanded_;
                    r.height_dip = kCardRowCompactHeightDip;
                    r.on_toggle = [this](bool next_val) {
                        input_wubi_expanded_ = next_val;
                        RebuildRows();
                    };
                    rows_.push_back(std::move(r));
                }

                if (input_wubi_expanded_) {
                    {
                        SettingRow r{};
                        r.kind = RowKind::Segmented;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"中/英文切换键", L"Chinese/English toggle key"));
                        r.height_dip = kCardRowCompactHeightDip;
                        r.segments = {
                            L"Shift",
                            L"Ctrl",
                            std::wstring(TrZhEn(L"无", L"None")),
                        };
                        r.active_segment = static_cast<size_t>(chs.wubi_english_switch_key);
                        r.on_segment_selected = [this](size_t idx) {
                            if (!owner_) return;
                            if (os::SetChsImeDwordSetting(
                                    L"Wubi English Switch Key", static_cast<uint32_t>(idx))) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    }

                    auto add_wubi_toggle = [this](
                        std::wstring title,
                        bool current_val,
                        const wchar_t* reg_name) {
                        SettingRow r{};
                        r.kind = RowKind::Toggle;
                        r.is_child_row = true;
                        r.title = std::move(title);
                        r.toggle_on = current_val;
                        r.height_dip = kCardRowCompactHeightDip;
                        r.on_toggle = [this, reg_name](bool next_val) {
                            if (!owner_) return;
                            if (os::SetChsImeDwordSetting(reg_name, next_val ? 1u : 0u)) {
                                owner_->RefreshInputSnapshot();
                            }
                        };
                        rows_.push_back(std::move(r));
                    };

                    add_wubi_toggle(
                        std::wstring(TrZhEn(L"五笔拼音混输", L"Wubi + Pinyin mixed input")),
                        chs.wubi_pinyin_mix,
                        L"PinyinMixEnable");
                    add_wubi_toggle(
                        std::wstring(TrZhEn(L"仅单字候选", L"Single-character candidates only")),
                        chs.wubi_single_char_only,
                        L"Wubi Single Char Candidate");
                    add_wubi_toggle(
                        std::wstring(TrZhEn(L"错码提示音", L"Beep on invalid code")),
                        chs.wubi_beep_enabled,
                        L"Wubi Beep Enable");

                    {
                        SettingRow r{};
                        r.kind = RowKind::Dropdown;
                        r.is_child_row = true;
                        r.title = std::wstring(TrZhEn(L"候选词数量", L"Candidate count"));
                        r.height_dip = kCardRowCompactHeightDip;

                        InlineActionBtn combo{};
                        combo.label = I18n::IsEnglish()
                            ? std::format(L"{}", chs.wubi_max_candidates)
                            : ZhUiStr(std::format(L"{} 个", chs.wubi_max_candidates));
                        combo.dropdown_chevron = true;
                        combo.on_click = [this](const RectI& anchor_px) {
                            ShowChsMaxCandidatesDropdownMenu(true, anchor_px);
                        };
                        r.buttons.push_back(std::move(combo));
                        rows_.push_back(std::move(r));
                    }
                }
            }
        }

        // Group 3: Configuration, logs & maintenance
        AddSectionHeader(std::wstring(TrZhEn(L"配置与维护", L"Configuration & maintenance")));

        const std::wstring cfg_dir_str =
            (owner_->ctx_.configCenter != nullptr)
                ? owner_->ctx_.configCenter->GetConfigDir().wstring()
                : std::wstring{};

        // 1. Config Folder
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"配置目录", L"Configuration folder"));
            r.subtitle = cfg_dir_str;
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn open_dir_btn{};
            open_dir_btn.label = std::wstring(TrZhEn(L"打开目录", L"Open folder"));
            open_dir_btn.icon = core::FluentIconGlyph::FolderOpen;
            open_dir_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenConfigFolderInFileManager();
            };
            r.buttons.push_back(std::move(open_dir_btn));
            rows_.push_back(std::move(r));
        }

        // 2. Restore Default Settings
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"恢复默认配置", L"Restore default settings"));
            r.subtitle = std::wstring(TrZhEn(
                L"保留壁纸与固定项",
                L"Keeps wallpaper and pinned items"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn reset_btn{};
            reset_btn.label = std::wstring(TrZhEn(L"恢复默认", L"Reset"));
            reset_btn.icon = core::FluentIconGlyph::History;
            reset_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    SetColorPickerInputsVisible(false);
                    owner_->active_modal_ = OverlayModalKind::RestoreDefaultsConfirm;
                    Invalidate();
                }
            };
            r.buttons.push_back(std::move(reset_btn));
            rows_.push_back(std::move(r));
        }

        // 3. Log Level (off / error / warn / info / debug)
        {
            const LogLevel cur_level = ParseLogLevel(app_cfg.general.log_level);
            SettingRow r{};
            r.kind = RowKind::Dropdown;
            r.title = std::wstring(TrZhEn(L"日志级别", L"Log level"));
            r.subtitle = std::wstring(TrZhEn(
                L"单文件上限 1 MB 自动轮转，闲时零写入，修改后立即生效",
                L"Auto-rotates at 1 MB with zero idle writes; applies immediately"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn combo{};
            combo.label = std::wstring(FormatLogLevelLabel(cur_level)) + L"  \u25BE";
            combo.on_click = [this, cur_level](const RectI& anchor_px) {
                ShowLogLevelDropdownMenu(cur_level, anchor_px);
            };
            r.buttons.push_back(std::move(combo));
            rows_.push_back(std::move(r));
        }

        // 2. Logs & Crash Dumps Folder + Clear
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"日志与转储目录", L"Logs & crash dumps"));
            r.subtitle = Logger::ResolveLogsDirectory();
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn clear_btn{};
            clear_btn.label = std::wstring(TrZhEn(L"清空日志", L"Clear"));
            clear_btn.icon = core::FluentIconGlyph::Delete;
            clear_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->ClearLogsAndDumpsWithToast();
            };
            r.buttons.push_back(std::move(clear_btn));

            InlineActionBtn open_logs_btn{};
            open_logs_btn.label = std::wstring(TrZhEn(L"打开目录", L"Open folder"));
            open_logs_btn.icon = core::FluentIconGlyph::FolderOpen;
            open_logs_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->OpenLogsFolderInFileManager();
            };
            r.buttons.push_back(std::move(open_logs_btn));
            rows_.push_back(std::move(r));
        }

        // 3. Restart LiteShell
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"重启 LiteShell", L"Restart LiteShell"));
            r.height_dip = kCardRowCompactHeightDip;

            InlineActionBtn restart_btn{};
            restart_btn.label = std::wstring(TrZhEn(L"重启 Shell", L"Restart"));
            restart_btn.icon = core::FluentIconGlyph::Restart;
            restart_btn.on_click = [this](const RectI&) {
                if (owner_) owner_->RequestHostRestart();
            };
            r.buttons.push_back(std::move(restart_btn));
            rows_.push_back(std::move(r));
        }

        // 4. Uninstall LiteShell
        {
            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::wstring(TrZhEn(L"卸载 LiteShell", L"Uninstall LiteShell"));
            r.subtitle = std::wstring(TrZhEn(
                L"恢复系统原生桌面 (explorer.exe)",
                L"Restores Windows Explorer"));
            r.height_dip = kCardRowTallHeightDip;

            InlineActionBtn uninst_btn{};
            uninst_btn.label = std::wstring(TrZhEn(L"卸载 Shell", L"Uninstall"));
            uninst_btn.icon = core::FluentIconGlyph::Delete;
            uninst_btn.danger = true;
            uninst_btn.on_click = [this](const RectI&) {
                if (owner_) {
                    SetColorPickerInputsVisible(false);
                    owner_->keep_user_config_ = false;
                    owner_->active_modal_ = OverlayModalKind::UninstallConfirm;
                    Invalidate();
                }
            };
            r.buttons.push_back(std::move(uninst_btn));
            rows_.push_back(std::move(r));
        }

        // Group 4: About & updates (kept last so update notifications' scrollToBottom lands here)
        AddSectionHeader(std::wstring(TrZhEn(L"关于与更新", L"About & updates")));

        // 1. Auto-check updates at startup
        {
            SettingRow r{};
            r.kind = RowKind::Toggle;
            r.title = std::wstring(TrZhEn(L"启动时自动检查更新", L"Check for updates at startup"));
            r.subtitle = std::wstring(TrZhEn(
                L"开机联网检测新版本并通过通知提醒",
                L"Silently check GitHub Releases after startup and notify when available"));
            r.height_dip = kCardRowTallHeightDip;
            r.toggle_on = app_cfg.general.auto_check_updates;
            r.on_toggle = [this](bool on) {
                if (!owner_ || !owner_->ctx_.configCenter) return;
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.general.auto_check_updates = on;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            rows_.push_back(std::move(r));
        }

        // 7. Version & Check for Updates (last item of System tab)
        {
            const UpdateSnapshot& upd = owner_->update_snapshot_;
            const std::string cur_ver_utf8 = !upd.current_version.empty()
                ? upd.current_version
                : UpdateService::GetCurrentVersionString();
            const std::wstring cur_ver_w = os::FileSystemUtils::Utf8ToWide(cur_ver_utf8);
            const std::wstring latest_ver_w = os::FileSystemUtils::Utf8ToWide(upd.latest_version);
            const bool has_active_ignored_ver =
                !app_cfg.general.ignored_update_version.empty() &&
                UpdateService::IsNewerVersion(app_cfg.general.ignored_update_version, cur_ver_utf8);
            const std::wstring ignored_ver_w = has_active_ignored_ver
                ? os::FileSystemUtils::Utf8ToWide(app_cfg.general.ignored_update_version)
                : std::wstring{};
            const bool is_latest_ignored =
                has_active_ignored_ver &&
                !upd.latest_version.empty() &&
                app_cfg.general.ignored_update_version == upd.latest_version;

            SettingRow r{};
            r.kind = RowKind::ActionPair;
            r.title = std::format(L"LiteShell v{}", cur_ver_w);
            r.height_dip = kCardRowTallHeightDip;
            r.exclude_from_unified_width = true;

            switch (upd.state) {
                case UpdateState::Checking: {
                    r.subtitle = std::wstring(TrZhEn(L"正在检查更新...", L"Checking for updates..."));
                    InlineActionBtn btn{};
                    btn.label = std::wstring(TrZhEn(L"检查中...", L"Checking..."));
                    btn.icon = core::FluentIconGlyph::Refresh;
                    btn.enabled = false;
                    r.buttons.push_back(std::move(btn));
                    break;
                }

                case UpdateState::UpToDate: {
                    r.subtitle = std::wstring(TrZhEn(L"当前已是最新版本", L"You're up to date"));
                    InlineActionBtn btn{};
                    btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                    btn.icon = core::FluentIconGlyph::Refresh;
                    btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CheckForUpdatesAsync(false);
                        }
                    };
                    r.buttons.push_back(std::move(btn));
                    break;
                }

                case UpdateState::Available: {
                    if (is_latest_ignored) {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Skipped notifications for v{}", latest_ver_w)
                            : ZhUiStr(std::format(L"已忽略版本 v{} 的更新提醒", latest_ver_w));

                        InlineActionBtn unignore_btn{};
                        unignore_btn.label = std::wstring(TrZhEn(L"恢复提醒", L"Unignore"));
                        unignore_btn.on_click = [this](const RectI&) {
                            if (!owner_ || !owner_->ctx_.configCenter) return;
                            auto cfg = owner_->ctx_.configCenter->GetConfig();
                            cfg.general.ignored_update_version.clear();
                            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                        };
                        r.buttons.push_back(std::move(unignore_btn));

                        InlineActionBtn check_btn{};
                        check_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                        check_btn.icon = core::FluentIconGlyph::Refresh;
                        check_btn.on_click = [this](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->CheckForUpdatesAsync(false);
                            }
                        };
                        r.buttons.push_back(std::move(check_btn));
                    } else {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"New version v{} is available", latest_ver_w)
                            : ZhUiStr(std::format(L"发现新版本 v{}，点击下载更新", latest_ver_w));

                        InlineActionBtn refresh_btn{};
                        refresh_btn.icon = core::FluentIconGlyph::Refresh;
                        refresh_btn.on_click = [this](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->CheckForUpdatesAsync(false);
                            }
                        };
                        r.buttons.push_back(std::move(refresh_btn));

                        InlineActionBtn skip_btn{};
                        skip_btn.label = std::wstring(TrZhEn(L"忽略此版本", L"Skip"));
                        const std::string ver_to_ignore = upd.latest_version;
                        skip_btn.on_click = [this, ver_to_ignore](const RectI&) {
                            if (!owner_ || !owner_->ctx_.configCenter) return;
                            auto cfg = owner_->ctx_.configCenter->GetConfig();
                            cfg.general.ignored_update_version = ver_to_ignore;
                            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                        };
                        r.buttons.push_back(std::move(skip_btn));

                        InlineActionBtn upd_btn{};
                        upd_btn.label = I18n::IsEnglish()
                            ? std::format(L"Update {}", latest_ver_w)
                            : ZhUiStr(std::format(L"更新 {}", latest_ver_w));
                        upd_btn.icon = core::FluentIconGlyph::Download;
                        upd_btn.accent = true;
                        upd_btn.on_click = [this](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->StartDownloadAsync();
                            }
                        };
                        r.buttons.push_back(std::move(upd_btn));
                    }
                    break;
                }

                case UpdateState::Downloading: {
                    r.height_dip = kCardRowTallHeightDip + 6.0f;
                    const double dl_mb = static_cast<double>(upd.downloaded_bytes) / (1024.0 * 1024.0);
                    if (upd.total_bytes > 0) {
                        const float ratio = std::clamp(
                            static_cast<float>(upd.downloaded_bytes) / static_cast<float>(upd.total_bytes),
                            0.0f,
                            1.0f);
                        const int pct = static_cast<int>(std::lround(ratio * 100.0f));
                        const double tot_mb = static_cast<double>(upd.total_bytes) / (1024.0 * 1024.0);
                        r.progress_ratio = ratio;
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Downloading v{} · {}% ({:.1f} / {:.1f} MB)", latest_ver_w, pct, dl_mb, tot_mb)
                            : ZhUiStr(std::format(L"正在下载 v{} · {}% ({:.1f} / {:.1f} MB)", latest_ver_w, pct, dl_mb, tot_mb));
                    } else {
                        r.progress_ratio = 0.0f;
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Downloading v{} · {:.1f} MB", latest_ver_w, dl_mb)
                            : ZhUiStr(std::format(L"正在下载 v{} · {:.1f} MB", latest_ver_w, dl_mb));
                    }

                    InlineActionBtn cancel_btn{};
                    cancel_btn.label = std::wstring(Tr(StringId::RunDialogCancel));
                    cancel_btn.icon = core::FluentIconGlyph::Cancel;
                    cancel_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CancelDownload();
                        }
                    };
                    r.buttons.push_back(std::move(cancel_btn));
                    break;
                }

                case UpdateState::Extracting: {
                    r.height_dip = kCardRowTallHeightDip + 6.0f;
                    r.progress_ratio = 1.0f;
                    r.subtitle = std::wstring(TrZhEn(
                        L"正在校验并解压更新包...",
                        L"Verifying and extracting package..."));

                    InlineActionBtn cancel_btn{};
                    cancel_btn.label = std::wstring(Tr(StringId::RunDialogCancel));
                    cancel_btn.icon = core::FluentIconGlyph::Cancel;
                    cancel_btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CancelDownload();
                        }
                    };
                    r.buttons.push_back(std::move(cancel_btn));
                    break;
                }

                case UpdateState::ReadyToDeploy: {
                    if (is_latest_ignored) {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"Skipped notifications for v{}", latest_ver_w)
                            : ZhUiStr(std::format(L"已忽略版本 v{} 的更新提醒", latest_ver_w));

                        InlineActionBtn unignore_btn{};
                        unignore_btn.label = std::wstring(TrZhEn(L"恢复提醒", L"Unignore"));
                        unignore_btn.on_click = [this](const RectI&) {
                            if (!owner_ || !owner_->ctx_.configCenter) return;
                            auto cfg = owner_->ctx_.configCenter->GetConfig();
                            cfg.general.ignored_update_version.clear();
                            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                        };
                        r.buttons.push_back(std::move(unignore_btn));

                        InlineActionBtn check_btn{};
                        check_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                        check_btn.icon = core::FluentIconGlyph::Refresh;
                        check_btn.on_click = [this](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->CheckForUpdatesAsync(false);
                            }
                        };
                        r.buttons.push_back(std::move(check_btn));
                    } else {
                        r.subtitle = I18n::IsEnglish()
                            ? std::format(L"v{} downloaded and verified, ready to deploy", latest_ver_w)
                            : ZhUiStr(std::format(L"v{} 已下载并校验完成，点击立即部署", latest_ver_w));

                        InlineActionBtn refresh_btn{};
                        refresh_btn.icon = core::FluentIconGlyph::Refresh;
                        refresh_btn.on_click = [this](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->CheckForUpdatesAsync(false);
                            }
                        };
                        r.buttons.push_back(std::move(refresh_btn));

                        InlineActionBtn del_btn{};
                        del_btn.icon = core::FluentIconGlyph::Delete;
                        del_btn.danger = true;
                        del_btn.on_click = [this, latest_ver_w](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->DeleteDownloadedUpdateAsync();
                                owner_->ShowToastInfo(I18n::IsEnglish()
                                    ? std::format(L"Removed downloaded v{} package", latest_ver_w)
                                    : ZhUiStr(std::format(L"已删除 v{} 更新包", latest_ver_w)));
                            }
                        };
                        r.buttons.push_back(std::move(del_btn));

                        InlineActionBtn deploy_btn{};
                        deploy_btn.label = std::wstring(TrZhEn(L"立即部署", L"Deploy now"));
                        deploy_btn.icon = core::FluentIconGlyph::CheckMark;
                        deploy_btn.accent = true;
                        deploy_btn.on_click = [this](const RectI&) {
                            if (owner_) {
                                SetColorPickerInputsVisible(false);
                                owner_->active_modal_ = OverlayModalKind::UpdateDeployConfirm;
                                Invalidate();
                            }
                        };
                        r.buttons.push_back(std::move(deploy_btn));
                    }
                    break;
                }

                case UpdateState::Error: {
                    switch (upd.error) {
                        case UpdateErrorKind::RateLimited:
                            r.subtitle = std::wstring(TrZhEn(
                                L"请求过于频繁，请稍后重试",
                                L"GitHub API rate limit reached, try again later"));
                            break;
                        case UpdateErrorKind::NoMatchingAsset:
                            r.subtitle = std::wstring(TrZhEn(
                                L"发布页未找到当前架构的更新包",
                                L"No matching package for this architecture"));
                            break;
                        case UpdateErrorKind::DownloadFailed:
                            r.subtitle = std::wstring(TrZhEn(
                                L"更新包下载失败，请重试",
                                L"Failed to download update package"));
                            break;
                        case UpdateErrorKind::ChecksumMismatch:
                            r.subtitle = std::wstring(TrZhEn(
                                L"更新包 SHA-256 校验失败，请重新下载",
                                L"Package SHA-256 verification failed"));
                            break;
                        case UpdateErrorKind::ExtractFailed:
                            r.subtitle = std::wstring(TrZhEn(
                                L"更新包解压失败，请重试",
                                L"Failed to extract update archive"));
                            break;
                        case UpdateErrorKind::DeployScriptMissing:
                            r.subtitle = std::wstring(TrZhEn(
                                L"更新包缺少 Deploy.ps1 部署脚本",
                                L"Deploy.ps1 was not found in the update package"));
                            break;
                        case UpdateErrorKind::DeployLaunchFailed:
                            r.subtitle = std::wstring(TrZhEn(
                                L"启动更新部署失败，请重试",
                                L"Failed to launch update deployment"));
                            break;
                        case UpdateErrorKind::NetworkFailed:
                        default:
                            r.subtitle = std::wstring(TrZhEn(
                                L"检查更新失败，请检查网络连接",
                                L"Failed to check for updates"));
                            break;
                    }

                    if (!upd.download_url.empty()) {
                        InlineActionBtn retry_dl_btn{};
                        retry_dl_btn.label = std::wstring(TrZhEn(L"重试下载", L"Retry download"));
                        retry_dl_btn.icon = core::FluentIconGlyph::Download;
                        retry_dl_btn.on_click = [this](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->StartDownloadAsync();
                            }
                        };
                        r.buttons.push_back(std::move(retry_dl_btn));
                    } else {
                        InlineActionBtn retry_btn{};
                        retry_btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                        retry_btn.icon = core::FluentIconGlyph::Refresh;
                        retry_btn.on_click = [this](const RectI&) {
                            if (owner_ && owner_->update_service_) {
                                owner_->update_service_->CheckForUpdatesAsync(false);
                            }
                        };
                        r.buttons.push_back(std::move(retry_btn));
                    }
                    break;
                }

                case UpdateState::Idle:
                default: {
                    r.subtitle = !ignored_ver_w.empty()
                        ? (I18n::IsEnglish()
                            ? std::format(L"Skipped notifications for v{}", ignored_ver_w)
                            : ZhUiStr(std::format(L"已忽略版本 v{} 的更新提醒", ignored_ver_w)))
                        : std::wstring(TrZhEn(
                            L"从 GitHub Releases 检查并热部署新版本",
                            L"Check GitHub Releases for new versions"));

                    if (!ignored_ver_w.empty()) {
                        InlineActionBtn unignore_btn{};
                        unignore_btn.label = std::wstring(TrZhEn(L"恢复提醒", L"Unignore"));
                        unignore_btn.on_click = [this](const RectI&) {
                            if (!owner_ || !owner_->ctx_.configCenter) return;
                            auto cfg = owner_->ctx_.configCenter->GetConfig();
                            cfg.general.ignored_update_version.clear();
                            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                        };
                        r.buttons.push_back(std::move(unignore_btn));
                    }

                    InlineActionBtn btn{};
                    btn.label = std::wstring(TrZhEn(L"检查更新", L"Check for updates"));
                    btn.icon = core::FluentIconGlyph::Refresh;
                    btn.on_click = [this](const RectI&) {
                        if (owner_ && owner_->update_service_) {
                            owner_->update_service_->CheckForUpdatesAsync(false);
                        }
                    };
                    r.buttons.push_back(std::move(btn));
                    break;
                }
            }

            const std::string& localized_notes = I18n::IsEnglish()
                ? (!upd.release_notes_en.empty() ? upd.release_notes_en : upd.release_notes_zh)
                : (!upd.release_notes_zh.empty() ? upd.release_notes_zh : upd.release_notes_en);
            const bool show_update_details =
                !is_latest_ignored &&
                (upd.state == UpdateState::Available ||
                 upd.state == UpdateState::Downloading ||
                 upd.state == UpdateState::Extracting ||
                 upd.state == UpdateState::ReadyToDeploy) &&
                (!localized_notes.empty() || !upd.release_url.empty());
            if (show_update_details) {
                r.header_button_count = r.buttons.size();
                r.detail_text = !localized_notes.empty()
                    ? os::FileSystemUtils::Utf8ToWide(localized_notes)
                    : std::wstring(TrZhEn(
                          L"此版本未附带简要说明，可在 GitHub 发布页查看完整变更。",
                          L"No summary provided; view full release notes on GitHub."));
                r.detail_expanded = update_notes_expanded_;
                r.detail_collapsed_lines = 3;

                InlineActionBtn toggle_btn{};
                toggle_btn.label = update_notes_expanded_
                    ? std::wstring(TrZhEn(L"收起", L"Show less"))
                    : std::wstring(TrZhEn(L"展开全部", L"Show more"));
                toggle_btn.icon = update_notes_expanded_
                    ? core::FluentIconGlyph::ChevronUp
                    : core::FluentIconGlyph::ChevronDown;
                toggle_btn.text_link = true;
                toggle_btn.hide_when_detail_fits = true;
                toggle_btn.on_click = [this](const RectI&) {
                    update_notes_expanded_ = !update_notes_expanded_;
                    RebuildRows();
                    if (update_notes_expanded_) {
                        ScrollToBottom();
                    }
                };
                r.buttons.push_back(std::move(toggle_btn));

                if (!upd.release_url.empty()) {
                    const std::wstring url_w = os::FileSystemUtils::Utf8ToWide(upd.release_url);
                    InlineActionBtn gh_btn{};
                    gh_btn.label = std::wstring(TrZhEn(L"在 GitHub 查看", L"View on GitHub"));
                    gh_btn.icon = core::FluentIconGlyph::OpenInNewWindow;
                    gh_btn.text_link = true;
                    gh_btn.on_click = [url_w](const RectI&) {
                        os::ProcessLauncher::OpenUriAsync(url_w);
                    };
                    r.buttons.push_back(std::move(gh_btn));
                }
            }

            rows_.push_back(std::move(r));
        }
    }

    // ------------------------------------------------------------------------
    // Dropdown Popup Helpers (reusing shared PopupMenuWindow)
    // ------------------------------------------------------------------------

    void EnsureSharedPopupReady() {
        if (!owner_) return;
        ui::PopupMenuWindow::Shared().Initialize(ui::PopupMenuServices{
            owner_->ctx_.renderEngine,
            owner_->ctx_.brushFontCache,
            owner_->ctx_.texturePool,
            owner_->ctx_.themeManager,
            owner_->ctx_.eventBus,
        });
    }

    [[nodiscard]] float ComputeDropdownMenuMinWidthDip(const RectI& anchor_px) const noexcept {
        const uint32_t dpi =
            (owner_ != nullptr && owner_->GetDpi() > 0) ? owner_->GetDpi() : kDefaultSystemDpi;
        const float anchor_w_dip = PhysicalToDip(anchor_px.Width(), dpi);
        return std::clamp(anchor_w_dip, 72.0f, 320.0f);
    }

    [[nodiscard]] static std::wstring_view FormatLogLevelLabel(LogLevel level) noexcept {
        switch (level) {
            case LogLevel::Off:   return TrZhEn(L"关闭", L"Off");
            case LogLevel::Error: return TrZhEn(L"仅错误", L"Error");
            case LogLevel::Warn:  return TrZhEn(L"警告", L"Warn");
            case LogLevel::Debug: return TrZhEn(L"调试", L"Debug");
            case LogLevel::Info:
            default:              return TrZhEn(L"信息 (默认)", L"Info (Default)");
        }
    }

    void ShowLogLevelDropdownMenu(LogLevel current_level, const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        static constexpr std::array<LogLevel, 5> kLevels = {
            LogLevel::Off,
            LogLevel::Error,
            LogLevel::Warn,
            LogLevel::Info,
            LogLevel::Debug,
        };

        std::vector<ui::PopupMenuItem> items;
        items.reserve(kLevels.size());
        auto alive = owner_->alive_token_;
        for (LogLevel lv : kLevels) {
            ui::PopupMenuItem item{};
            item.label = std::wstring(FormatLogLevelLabel(lv));
            item.is_checked = (lv == current_level);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, lv]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                    !owner_ || !owner_->ctx_.configCenter) {
                    return;
                }
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.general.log_level = LogLevelToString(lv);
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.left, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowDepthDropdownMenu(size_t root_idx, int32_t current_depth, const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        std::vector<ui::PopupMenuItem> items;
        items.reserve(6);
        auto alive = owner_->alive_token_;
        for (int32_t d = 1; d <= 6; ++d) {
            ui::PopupMenuItem item{};
            item.label = I18n::IsEnglish()
                ? std::format(L"Depth {} {}", d, d == 1 ? L"(Root only)" : L"levels")
                : ZhUiStr(std::format(L"扫描深度 {} 层{}", d, d == 1 ? L" (仅当前层)" : L""));
            item.is_checked = (d == current_depth);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, root_idx, d]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                    !owner_ || !owner_->ctx_.configCenter) {
                    return;
                }
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                auto roots = core::ResolveEffectiveLauncherScanRoots(cfg.launcher_plugin);
                if (root_idx < roots.size()) {
                    roots[root_idx].max_depth = d;
                    cfg.launcher_plugin.scan_roots_customized = true;
                    cfg.launcher_plugin.scan_roots = std::move(roots);
                    cfg.launcher_plugin.custom_roots.clear();
                    cfg.launcher_plugin.custom_paths.clear();
                    cfg.launcher_plugin.disabled_default_sources.clear();
                    (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                }
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.left, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowClipboardLimitDropdownMenu(uint32_t current_limit, const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        constexpr uint32_t kPresets[] = {0u, 50u, 100u, 200u, 500u};
        std::vector<ui::PopupMenuItem> items;
        items.reserve(std::size(kPresets));
        auto alive = owner_->alive_token_;
        for (uint32_t limit : kPresets) {
            ui::PopupMenuItem item{};
            item.label = FormatClipboardLimitLabel(limit);
            item.is_checked = (limit == current_limit);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, limit]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                    !owner_ || !owner_->ctx_.configCenter) {
                    return;
                }
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.clipboard_plugin.max_history_items = limit;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
                RebuildRows();
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.left, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowRecordingGpuDropdownMenu(const std::string& current_gpu_id, const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        if (!owner_->recording_gpus_loaded_ && !owner_->recording_gpus_loading_) {
            owner_->RefreshRecordingGpusAsync();
        }

        std::vector<ui::PopupMenuItem> items;
        items.reserve(owner_->recording_gpu_adapters_.size() + 1u);
        auto alive = owner_->alive_token_;

        {
            ui::PopupMenuItem auto_item{};
            auto_item.label = std::wstring(TrZhEn(L"自动", L"Auto"));
            auto_item.shortcut_hint = std::wstring(TrZhEn(L"跟随屏幕", L"Follow display"));
            auto_item.is_checked = current_gpu_id.empty();
            auto_item.is_radio_check = true;
            auto_item.on_invoke = [this, alive]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                    !owner_ || !owner_->ctx_.configCenter) {
                    return;
                }
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.record_gpu_id.clear();
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            items.push_back(std::move(auto_item));
        }

        for (const auto& gpu : owner_->recording_gpu_adapters_) {
            ui::PopupMenuItem item{};
            item.label = os::FormatGpuAdapterDisplayLabel(gpu);
            item.shortcut_hint = os::FormatGpuAdapterCodecsSummary(gpu);
            item.is_checked = (!current_gpu_id.empty() && gpu.id == current_gpu_id);
            item.is_radio_check = true;
            std::string chosen_id = gpu.id;
            item.on_invoke = [this, alive, chosen_id = std::move(chosen_id)]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                    !owner_ || !owner_->ctx_.configCenter) {
                    return;
                }
                auto cfg = owner_->ctx_.configCenter->GetConfig();
                cfg.screen_capture_plugin.record_gpu_id = chosen_id;
                (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.left, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.max_width_dip = 460.0f;
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowMonitorDropdownMenu(const RectI& anchor_px) {
        if (!owner_ || owner_->displays_.size() <= 1) return;
        EnsureSharedPopupReady();

        std::vector<ui::PopupMenuItem> items;
        auto alive = owner_->alive_token_;
        for (size_t i = 0; i < owner_->displays_.size(); ++i) {
            ui::PopupMenuItem item{};
            item.label = owner_->displays_[i].friendly_name;
            item.is_checked = (i == owner_->selected_display_index_);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, i]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                owner_->selected_display_index_ = i;
                RebuildRows();
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowRefreshRateDropdownMenu(const RectI& anchor_px) {
        if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
        EnsureSharedPopupReady();

        const auto& disp = owner_->displays_[owner_->selected_display_index_];
        std::vector<ui::PopupMenuItem> items;
        auto alive = owner_->alive_token_;
        for (uint32_t hz : disp.supported_hz) {
            ui::PopupMenuItem item{};
            item.label = std::format(L"{} Hz", hz);
            item.is_checked = (!disp.adv.drr_enabled && hz == disp.current_hz);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, hz]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                (void)owner_->ApplySelectedDisplayRefreshRate(hz);
                RebuildRows();
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowWallpaperFitDropdownMenu(core::WallpaperFitMode current_fit, const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        static constexpr std::array<core::WallpaperFitMode, 5> kFits = {
            core::WallpaperFitMode::Fill,
            core::WallpaperFitMode::Fit,
            core::WallpaperFitMode::Stretch,
            core::WallpaperFitMode::Tile,
            core::WallpaperFitMode::Center,
        };

        std::vector<ui::PopupMenuItem> items;
        items.reserve(kFits.size());
        auto alive = owner_->alive_token_;
        for (core::WallpaperFitMode fit : kFits) {
            ui::PopupMenuItem item{};
            item.label = std::wstring(FormatWallpaperFitLabel(fit));
            item.is_checked = (fit == current_fit);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, fit]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) ||
                    !owner_ || !owner_->ctx_.configCenter) {
                    return;
                }
                auto updated = owner_->ctx_.configCenter->GetThemeConfig();
                updated.wallpaper.fit_mode = WallpaperFitModeToConfigString(fit);
                (void)core::ThemeManager::ApplySystemWallpaperFitStyle(fit);
                (void)owner_->ctx_.configCenter->SaveThemeConfig(updated, true);
                if (owner_->ctx_.themeManager) {
                    (void)owner_->ctx_.themeManager->RefreshTheme(true);
                }
                RebuildRows();
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowDpiScaleDropdownMenu(const RectI& anchor_px) {
        if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
        EnsureSharedPopupReady();

        const auto& disp = owner_->displays_[owner_->selected_display_index_];
        const std::wstring dev_name = disp.device_name;
        std::vector<ui::PopupMenuItem> items;
        items.reserve(disp.adv.dpi_values.size());
        auto alive = owner_->alive_token_;
        for (uint32_t dpi : disp.adv.dpi_values) {
            ui::PopupMenuItem item{};
            const bool is_rec = (dpi == disp.adv.recommended_dpi_percent);
            item.label = std::format(
                L"{}%{}",
                dpi,
                is_rec ? TrZhEn(L" (推荐)", L" (Recommended)") : std::wstring_view{});
            item.is_checked = (dpi == disp.adv.current_dpi_percent);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, dev_name, dpi]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                if (!os::SetDisplayDpiScale(dev_name, dpi)) {
                    owner_->ShowToastWarning(std::wstring(TrZhEn(
                        L"显示缩放比例切换失败",
                        L"Failed to apply the selected display scale")));
                }
                owner_->RefreshDisplaySnapshots();
                RebuildRows();
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowOrientationDropdownMenu(const RectI& anchor_px) {
        if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
        EnsureSharedPopupReady();

        const auto& disp = owner_->displays_[owner_->selected_display_index_];
        static constexpr std::array<uint32_t, 4> kOrientations = {
            DMDO_DEFAULT,
            DMDO_90,
            DMDO_180,
            DMDO_270,
        };

        std::vector<ui::PopupMenuItem> items;
        items.reserve(kOrientations.size());
        auto alive = owner_->alive_token_;
        for (uint32_t orient : kOrientations) {
            ui::PopupMenuItem item{};
            item.label = std::wstring(FormatOrientationLabel(orient));
            item.is_checked = (orient == disp.adv.orientation);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, orient]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                (void)owner_->ApplySelectedDisplayOrientation(orient);
                RebuildRows();
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowPowerModeDropdownMenu(
        os::PowerPerformanceMode current_mode,
        const RectI& anchor_px,
        std::function<void(os::PowerPerformanceMode)> on_pick) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        static constexpr std::array<os::PowerPerformanceMode, 3> kModes = {
            os::PowerPerformanceMode::BestPowerEfficiency,
            os::PowerPerformanceMode::Balanced,
            os::PowerPerformanceMode::BestPerformance,
        };

        std::vector<ui::PopupMenuItem> items;
        items.reserve(kModes.size());
        auto alive = owner_->alive_token_;
        for (os::PowerPerformanceMode mode : kModes) {
            ui::PopupMenuItem item{};
            item.label = FormatPowerPerformanceModeLabel(mode);
            item.is_checked = (mode == current_mode);
            item.is_radio_check = true;
            item.on_invoke = [alive, on_pick, mode]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire)) return;
                if (on_pick) {
                    on_pick(mode);
                }
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowPowerTimeoutDropdownMenu(
        uint32_t current_sec,
        const RectI& anchor_px,
        std::function<void(uint32_t)> on_pick) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        static constexpr std::array<uint32_t, 9> kPresets = {
            60u, 180u, 300u, 600u, 900u, 1800u, 3600u, 7200u, 0u,
        };

        std::vector<ui::PopupMenuItem> items;
        items.reserve(kPresets.size());
        auto alive = owner_->alive_token_;
        for (uint32_t sec : kPresets) {
            ui::PopupMenuItem item{};
            item.label = FormatTimeoutSecondsLabel(sec);
            item.is_checked = (sec == current_sec);
            item.is_radio_check = true;
            item.on_invoke = [alive, on_pick, sec]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire)) return;
                if (on_pick) {
                    on_pick(sec);
                }
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowResolutionDropdownMenu(const RectI& anchor_px) {
        if (!owner_ || owner_->selected_display_index_ >= owner_->displays_.size()) return;
        EnsureSharedPopupReady();

        const auto& disp = owner_->displays_[owner_->selected_display_index_];
        std::vector<ui::PopupMenuItem> items;
        auto alive = owner_->alive_token_;
        for (const auto& res : disp.supported_resolutions) {
            ui::PopupMenuItem item{};
            item.label = std::format(L"{} \u00D7 {}", res.width, res.height);
            item.is_checked =
                (res.width == disp.current_width && res.height == disp.current_height);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, w = res.width, h = res.height]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                (void)owner_->ApplySelectedDisplayResolution(w, h);
                RebuildRows();
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ApplyTouchpadMutation(std::function<void(os::TouchpadSettingsSnapshot&)> mutator) {
        if (!owner_ || !mutator) {
            return;
        }
        os::TouchpadSettingsSnapshot next = owner_->touchpad_snapshot_;
        mutator(next);
        if (!os::ApplyTouchpadSettings(next)) {
            owner_->ShowToastWarning(std::wstring(TrZhEn(
                L"触控板设置应用失败",
                L"Failed to apply touchpad settings")));
        }
        owner_->touchpad_snapshot_ = os::QueryTouchpadSettings();
        RebuildRows();
    }

    void ShowTouchpadSensitivityDropdownMenu(const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        const uint32_t current = owner_->touchpad_snapshot_.sensitivity_level;
        std::vector<ui::PopupMenuItem> items;
        items.reserve(5);
        auto alive = owner_->alive_token_;
        for (uint32_t level = 0u; level <= 4u; ++level) {
            ui::PopupMenuItem item{};
            item.label = std::wstring(FormatTouchpadSensitivityLabel(level));
            item.is_checked = (level == current);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, level]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                ApplyTouchpadMutation([level](os::TouchpadSettingsSnapshot& s) {
                    s.sensitivity_level = level;
                });
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowTouchpadCursorSpeedDropdownMenu(const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        const uint32_t current = owner_->touchpad_snapshot_.cursor_speed;
        static constexpr std::array<uint32_t, 5> kPresets = {4u, 7u, 10u, 14u, 18u};
        std::vector<uint32_t> speeds(kPresets.begin(), kPresets.end());
        if (std::find(speeds.begin(), speeds.end(), current) == speeds.end() &&
            current >= 1u && current <= 20u) {
            speeds.push_back(current);
            std::sort(speeds.begin(), speeds.end());
        }

        std::vector<ui::PopupMenuItem> items;
        items.reserve(speeds.size());
        auto alive = owner_->alive_token_;
        for (uint32_t speed : speeds) {
            ui::PopupMenuItem item{};
            item.label = FormatTouchpadCursorSpeedLabel(speed);
            item.is_checked = (speed == current);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, speed]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                ApplyTouchpadMutation([speed](os::TouchpadSettingsSnapshot& s) {
                    s.cursor_speed = speed;
                });
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowTouchpadScrollDirectionDropdownMenu(const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        const bool current_rev = owner_->touchpad_snapshot_.scroll_direction_reversed;
        static constexpr std::array<bool, 2> kOptions = {false, true};
        std::vector<ui::PopupMenuItem> items;
        items.reserve(kOptions.size());
        auto alive = owner_->alive_token_;
        for (bool rev : kOptions) {
            ui::PopupMenuItem item{};
            item.label = std::wstring(FormatTouchpadScrollDirectionLabel(rev));
            item.is_checked = (rev == current_rev);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, rev]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                ApplyTouchpadMutation([rev](os::TouchpadSettingsSnapshot& s) {
                    s.scroll_direction_reversed = rev;
                });
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowAddInputProfileMenu(const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        const auto& catalog = owner_->EnsureInputCatalogLoaded();
        const auto& enabled = owner_->input_snapshot_.enabled_profiles;
        auto is_enabled = [&](std::wstring_view tip_id) noexcept {
            for (const auto& p : enabled) {
                if (::_wcsicmp(p.id.c_str(), std::wstring(tip_id).c_str()) == 0) {
                    return true;
                }
            }
            return false;
        };

        std::vector<ui::PopupMenuItem> root_items;
        root_items.reserve(catalog.size());
        auto alive = owner_->alive_token_;

        for (const auto& grp : catalog) {
            ui::PopupMenuItem lang_item{};
            lang_item.label = grp.language_name;
            lang_item.icon = core::FluentIconGlyph::NetworkGlobe;
            lang_item.submenu_items.reserve(grp.profiles.size());

            for (const auto& prof : grp.profiles) {
                ui::PopupMenuItem sub{};
                sub.label = prof.display_name;
                const bool already = is_enabled(prof.id);
                sub.is_checked = already;
                sub.is_enabled = !already;
                if (!already) {
                    const std::wstring tip_id = prof.id;
                    const std::wstring lang_tag = grp.language_tag;
                    const std::wstring tip_name = prof.display_name;
                    sub.on_invoke = [this, alive, tip_id, lang_tag, tip_name]() {
                        if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                        if (os::AddInputProfile(tip_id, lang_tag)) {
                            input_profiles_expanded_ = true;
                            owner_->RefreshInputSnapshot();
                            owner_->ShowToastInfo(I18n::IsEnglish()
                                ? std::format(L"Added {}", tip_name)
                                : ZhUiStr(std::format(L"已添加 {}", tip_name)));
                        } else {
                            owner_->ShowToastWarning(std::wstring(TrZhEn(
                                L"添加键盘/输入法失败", L"Failed to add keyboard or IME")));
                        }
                    };
                }
                lang_item.submenu_items.push_back(std::move(sub));
            }

            if (!lang_item.submenu_items.empty()) {
                root_items.push_back(std::move(lang_item));
            }
        }

        if (root_items.empty()) {
            owner_->ShowToastWarning(std::wstring(TrZhEn(
                L"未枚举到可添加的系统键盘或输入法",
                L"No installable keyboards or IMEs found")));
            return;
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = 220.0f;
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(root_items));
    }

    void ShowInputOverrideDropdownMenu(const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        const auto& snap = owner_->input_snapshot_;
        std::vector<ui::PopupMenuItem> items;
        items.reserve(snap.enabled_profiles.size() + 1u);
        auto alive = owner_->alive_token_;

        {
            ui::PopupMenuItem auto_item{};
            auto_item.label = std::wstring(TrZhEn(
                L"跟随默认项", L"Follow default"));
            auto_item.is_checked = snap.default_override_id.empty();
            auto_item.is_radio_check = true;
            auto_item.on_invoke = [this, alive]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                if (os::SetInputMethodOverride(L"")) {
                    owner_->RefreshInputSnapshot();
                }
            };
            items.push_back(std::move(auto_item));
        }

        for (const auto& prof : snap.enabled_profiles) {
            ui::PopupMenuItem item{};
            item.label = std::format(L"{} - {}", prof.language_name, prof.display_name);
            item.is_checked = !snap.default_override_id.empty() &&
                (::_wcsicmp(prof.id.c_str(), snap.default_override_id.c_str()) == 0);
            item.is_radio_check = true;
            const std::wstring tip_id = prof.id;
            item.on_invoke = [this, alive, tip_id]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                if (os::SetInputMethodOverride(tip_id)) {
                    owner_->RefreshInputSnapshot();
                }
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowDoublePinyinSchemeDropdownMenu(const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        const uint32_t current = owner_->input_snapshot_.chs_ime.double_pinyin_scheme;
        static constexpr std::array<uint32_t, 4> kBuiltinSchemes = {0u, 1u, 2u, 3u};
        std::vector<ui::PopupMenuItem> items;
        items.reserve(kBuiltinSchemes.size());
        auto alive = owner_->alive_token_;

        for (uint32_t sch : kBuiltinSchemes) {
            ui::PopupMenuItem item{};
            item.label = std::wstring(FormatDoublePinyinSchemeLabel(sch));
            item.is_checked = (sch == current);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, sch]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                if (os::SetChsImeDwordSetting(L"DoublePinyinScheme", sch)) {
                    owner_->RefreshInputSnapshot();
                }
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowChsMaxCandidatesDropdownMenu(bool is_wubi, const RectI& anchor_px) {
        if (!owner_) return;
        EnsureSharedPopupReady();

        const uint32_t current = is_wubi
            ? owner_->input_snapshot_.chs_ime.wubi_max_candidates
            : owner_->input_snapshot_.chs_ime.pinyin_max_candidates;
        std::vector<ui::PopupMenuItem> items;
        items.reserve(7);
        auto alive = owner_->alive_token_;

        for (uint32_t n = 3u; n <= 9u; ++n) {
            ui::PopupMenuItem item{};
            item.label = I18n::IsEnglish()
                ? (n == 5u ? L"5 (Default)" : std::format(L"{}", n))
                : ZhUiStr(n == 5u ? L"5 个（默认）" : std::format(L"{} 个", n));
            item.is_checked = (n == current);
            item.is_radio_check = true;
            item.on_invoke = [this, alive, is_wubi, n]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                if (os::SetChsCandidateWindowMaxCandidates(is_wubi, n)) {
                    owner_->RefreshInputSnapshot();
                }
            };
            items.push_back(std::move(item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    void ShowPrinterManageMenu(
        const std::wstring& printer_name,
        bool is_default,
        const RectI& anchor_px) {
        if (!owner_ || printer_name.empty()) return;
        EnsureSharedPopupReady();

        std::vector<ui::PopupMenuItem> items;
        items.reserve(4);
        auto alive = owner_->alive_token_;

        if (!is_default) {
            ui::PopupMenuItem def_item{};
            def_item.label = std::wstring(TrZhEn(L"设为默认打印机", L"Set as default"));
            def_item.icon = core::FluentIconGlyph::CheckMark;
            def_item.on_invoke = [this, alive, printer_name]() {
                if (!alive || !alive->alive.load(std::memory_order_acquire) || !owner_) return;
                SettingsDialogWindow* dlg = owner_;
                if (dlg->ctx_.threadPool != nullptr && dlg->ctx_.eventBus != nullptr) {
                    std::weak_ptr<AsyncLifetime> weak_alive = alive;
                    auto* bus = dlg->ctx_.eventBus;
                    dlg->ctx_.threadPool->SubmitMta([dlg, weak_alive, bus, printer_name]() {
                        const bool ok = os::SetDefaultPrinterByName(printer_name);
                        bus->PostCallbackToMainThread([dlg, weak_alive, ok]() {
                            auto guard = weak_alive.lock();
                            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                                return;
                            }
                            if (!ok) {
                                dlg->ShowToastWarning(std::wstring(TrZhEn(
                                    L"设置默认打印机失败",
                                    L"Failed to set default printer")));
                            }
                            dlg->RefreshPrintersAsync();
                        });
                    });
                } else {
                    if (!os::SetDefaultPrinterByName(printer_name)) {
                        dlg->ShowToastWarning(std::wstring(TrZhEn(
                            L"设置默认打印机失败",
                            L"Failed to set default printer")));
                    }
                    dlg->RefreshPrintersAsync();
                }
            };
            items.push_back(std::move(def_item));
        }

        {
            ui::PopupMenuItem queue_item{};
            queue_item.label = std::wstring(TrZhEn(L"打开打印队列", L"Open print queue"));
            queue_item.icon = core::FluentIconGlyph::Print;
            queue_item.on_invoke = [dlg = owner_, printer_name]() {
                if (dlg) dlg->HideDialog(true);
                os::LaunchPrinterQueue(printer_name);
            };
            items.push_back(std::move(queue_item));
        }

        {
            ui::PopupMenuItem pref_item{};
            pref_item.label = std::wstring(TrZhEn(L"打印首选项", L"Printing preferences"));
            pref_item.icon = core::FluentIconGlyph::Settings;
            pref_item.on_invoke = [dlg = owner_, printer_name]() {
                if (dlg) dlg->HideDialog(true);
                os::LaunchPrinterPreferences(printer_name);
            };
            items.push_back(std::move(pref_item));
        }

        {
            ui::PopupMenuItem prop_item{};
            prop_item.label = std::wstring(TrZhEn(L"打印机属性", L"Printer properties"));
            prop_item.icon = core::FluentIconGlyph::Properties;
            prop_item.on_invoke = [dlg = owner_, printer_name]() {
                if (dlg) dlg->HideDialog(true);
                os::LaunchPrinterProperties(printer_name);
            };
            items.push_back(std::move(prop_item));
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{anchor_px.right, anchor_px.bottom + 2};
        placement.exclude_rect = anchor_px;
        placement.monitor = owner_->active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.min_width_dip = ComputeDropdownMenuMinWidthDip(anchor_px);
        placement.dismiss_other_flyouts = false;
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            owner_->GetHwnd(), placement, std::move(items));
    }

    // ------------------------------------------------------------------------
    // Row Coordinate Calculation & Hit Testing
    // ------------------------------------------------------------------------

    struct NavMeta {
        core::FluentIconGlyph icon;
        std::wstring_view zh;
        std::wstring_view en;
    };

    static constexpr std::array<NavMeta, static_cast<size_t>(NavTab::Count)> kNavTabs = {{
        {core::FluentIconGlyph::Personalize, L"个性化", L"Personalization"},
        {core::FluentIconGlyph::TaskbarPanels, L"任务栏与面板", L"Taskbar & panels"},
        {core::FluentIconGlyph::AllApps, L"LiteShell 组件", L"LiteShell components"},
        {core::FluentIconGlyph::Devices, L"硬件与设备", L"Hardware & devices"},
        {core::FluentIconGlyph::ShieldAdmin, L"Windows 安全中心", L"Windows Security"},
        {core::FluentIconGlyph::WindowsUpdate, L"Windows 更新", L"Windows Update"},
        {core::FluentIconGlyph::SystemDevice, L"系统", L"System"},
    }};

    [[nodiscard]] static std::vector<NavTab> GetVisibleNavTabs() {
        std::vector<NavTab> tabs = {
            NavTab::Personalization,
            NavTab::TaskbarAndPanels,
            NavTab::Launcher,
            NavTab::Display,
        };
        if (os::IsDefenderAvailable()) {
            tabs.push_back(NavTab::Security);
        }
        tabs.push_back(NavTab::WindowsUpdate);
        tabs.push_back(NavTab::System);
        return tabs;
    }

    [[nodiscard]] float EstimateTextWidthDip(
        std::wstring_view text,
        float per_ascii_dip = 7.2f,
        core::TextFormatRole role = core::TextFormatRole::Caption) const noexcept {
        if (owner_ && owner_->ctx_.brushFontCache) {
            if (auto layout = owner_->ctx_.brushFontCache->CreateTextLayout(
                    text, role, 600.0f, 32.0f, false)) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    return std::ceil(tm.widthIncludingTrailingWhitespace);
                }
            }
        }
        float w = 0.0f;
        for (wchar_t ch : text) {
            w += (ch >= 0x80) ? (per_ascii_dip * 1.85f) : per_ascii_dip;
        }
        return w;
    }

    [[nodiscard]] float ComputeSidebarWidthDip() const noexcept {
        float max_label_w = 0.0f;
        const auto visible_tabs = GetVisibleNavTabs();
        for (const NavTab tab_id : visible_tabs) {
            const auto& tab = kNavTabs[static_cast<size_t>(tab_id)];
            const std::wstring_view label = TrZhEn(tab.zh, tab.en);
            max_label_w = (std::max)(
                max_label_w,
                EstimateTextWidthDip(label, 8.0f, core::TextFormatRole::BodyStrong));
        }
        const float computed = kNavHorzInsetDip * 2.0f + 38.0f + max_label_w + 14.0f;
        return std::clamp(computed, kMinSidebarWidthDip, kMaxSidebarWidthDip);
    }

    struct PowerGridMetrics {
        float label_col_w = 160.0f;
        float col_gap = 12.0f;
        float val_col_w = 120.0f;
        float btn_w = 116.0f;
    };

    [[nodiscard]] static PowerGridMetrics ComputePowerGridMetrics(float inner_w) noexcept {
        PowerGridMetrics m{};
        m.col_gap = (inner_w < 360.0f) ? 8.0f : 12.0f;
        m.label_col_w = std::clamp(inner_w * 0.40f, 128.0f, 200.0f);
        m.val_col_w = (std::max)(80.0f, (inner_w - m.label_col_w - m.col_gap) * 0.5f);
        m.btn_w = std::clamp(m.val_col_w - 8.0f, 76.0f, 136.0f);
        return m;
    }

    [[nodiscard]] float ComputeInlineButtonWidthDip(const InlineActionBtn& btn) const noexcept {
        float w = 0.0f;
        if (btn.has_color_preview) {
            const float text_w = EstimateTextWidthDip(btn.label, 7.6f);
            w = (std::max)(104.0f, 10.0f + 14.0f + 8.0f + text_w + 12.0f);
        } else if (btn.label.empty()) {
            w = 32.0f;
        } else {
            const float icon_extra = (btn.icon != core::FluentIconGlyph::None) ? 20.0f : 0.0f;
            const float chevron_extra = btn.dropdown_chevron ? 18.0f : 0.0f;
            w = (std::max)(66.0f, EstimateTextWidthDip(btn.label) + 26.0f + icon_extra + chevron_extra);
        }
        return (std::max)(w, btn.min_width_dip);
    }

    void LayoutRowCoordinates() {
        sidebar_width_dip_ = ComputeSidebarWidthDip();
        const RectF vp = GetContentViewportRect();
        const float card_left = kContentPadHorzDip;
        const float card_right = (std::max)(card_left + 120.0f, vp.Width() - kContentPadHorzDip);
        const float max_action_pair_btn_w = (std::max)(66.0f, (card_right - card_left) - 140.0f);
        float unified_action_pair_btn_w = 0.0f;
        for (const auto& row : rows_) {
            if (row.kind == RowKind::ActionPair && !row.exclude_from_unified_width &&
                row.buttons.size() == 1 && !row.buttons[0].label.empty()) {
                unified_action_pair_btn_w =
                    (std::max)(unified_action_pair_btn_w, ComputeInlineButtonWidthDip(row.buttons[0]));
            }
        }
        unified_action_pair_btn_w = (std::min)(unified_action_pair_btn_w, max_action_pair_btn_w);

        float y = kContentPadTopDip;

        for (size_t i = 0; i < rows_.size(); ++i) {
            auto& row = rows_[i];
            if (row.kind == RowKind::SectionHeader && i > 0) {
                y += 10.0f;
            }
            row.top_dip = y;

            if (row.checkable) {
                row.checkbox_rect_dip = RectF::FromXYWH(
                    card_left + 14.0f,
                    row.top_dip + std::round((row.height_dip - 16.0f) * 0.5f),
                    16.0f,
                    16.0f);
            }

            if (row.kind == RowKind::Segmented && !row.segments.empty()) {
                row.segment_rects_dip.clear();
                row.segment_rects_dip.reserve(row.segments.size());
                std::vector<float> seg_widths;
                seg_widths.reserve(row.segments.size());
                float total_w = 6.0f;
                for (const auto& s : row.segments) {
                    const float sw = (std::max)(54.0f, EstimateTextWidthDip(s) + 22.0f);
                    seg_widths.push_back(sw);
                    total_w += sw + 2.0f;
                }
                total_w += 2.0f;
                const float seg_h = 28.0f;
                const float seg_top = row.top_dip + (row.height_dip - seg_h) * 0.5f;
                float sx = card_right - 12.0f - total_w + 4.0f;
                for (float sw : seg_widths) {
                    row.segment_rects_dip.push_back(RectF::FromXYWH(sx, seg_top, sw, seg_h));
                    sx += sw + 2.0f;
                }
            } else if (row.kind == RowKind::Toggle) {
                row.toggle_rect_dip = RectF::FromXYWH(
                    card_right - 14.0f - 40.0f,
                    row.top_dip + (row.height_dip - 20.0f) * 0.5f,
                    40.0f,
                    20.0f);
            } else if (row.kind == RowKind::ButtonStrip && !row.buttons.empty()) {
                const float content_left = card_left + 14.0f;
                const float content_right = (std::max)(content_left + 80.0f, card_right - 14.0f);
                const float max_btn_w = content_right - content_left;
                const float btn_h = 28.0f;
                const float gap_x = 8.0f;
                const float gap_y = 8.0f;
                float bx = content_left;
                float by = row.top_dip + (row.title.empty() ? 10.0f : 32.0f);
                for (auto& btn : row.buttons) {
                    const float icon_extra = (btn.icon != core::FluentIconGlyph::None) ? 20.0f : 0.0f;
                    const float bw = std::clamp(
                        EstimateTextWidthDip(btn.label) + 24.0f + icon_extra,
                        74.0f,
                        max_btn_w);
                    if (bx > content_left && bx + bw > content_right) {
                        bx = content_left;
                        by += btn_h + gap_y;
                    }
                    btn.hit_rect_dip = RectF::FromXYWH(bx, by, bw, btn_h);
                    bx += bw + gap_x;
                }
                row.height_dip = (by + btn_h + 10.0f) - row.top_dip;
            } else if (row.kind == RowKind::TagChips) {
                if (row.buttons.empty()) {
                    row.height_dip = kCardRowTallHeightDip;
                } else {
                    const float content_left = card_left + 14.0f;
                    const float content_right = (std::max)(content_left + 80.0f, card_right - 14.0f);
                    const float max_chip_w = content_right - content_left;
                    const float chip_h = 26.0f;
                    const float gap_x = 8.0f;
                    const float gap_y = 7.0f;

                    float cx = content_left;
                    float cy = row.top_dip + 34.0f;
                    for (auto& chip : row.buttons) {
                        const float cw = std::clamp(
                            EstimateTextWidthDip(chip.label) + 34.0f,
                            52.0f,
                            max_chip_w);
                        if (cx > content_left && cx + cw > content_right) {
                            cx = content_left;
                            cy += chip_h + gap_y;
                        }
                        chip.hit_rect_dip = RectF::FromXYWH(cx, cy, cw, chip_h);
                        cx += cw + gap_x;
                    }
                    row.height_dip = (cy + chip_h + 12.0f) - row.top_dip;
                }
            } else if (row.kind == RowKind::PowerTimeoutGrid) {
                const float pad_x = 14.0f;
                const float pad_y = 8.0f;
                const float inner_left = card_left + pad_x;
                const float inner_right = card_right - pad_x;
                const float inner_w = (std::max)(180.0f, inner_right - inner_left);
                constexpr float kBtnH = 30.0f;

                if (row.grid_cells.size() >= 2u && (row.grid_cells.size() % 2u) == 0u) {
                    const size_t grid_rows = row.grid_cells.size() / 2u;
                    constexpr float kHeaderH = 30.0f;
                    constexpr float kDataRowH = 44.0f;
                    const PowerGridMetrics gm = ComputePowerGridMetrics(inner_w);

                    for (size_t c = 0; c < row.grid_cells.size(); ++c) {
                        const size_t r_idx = c / 2u;
                        const size_t col_idx = c % 2u;
                        const float col_left =
                            inner_left + gm.label_col_w + static_cast<float>(col_idx) * (gm.val_col_w + gm.col_gap);
                        const float row_y = row.top_dip + pad_y + kHeaderH + static_cast<float>(r_idx) * kDataRowH;
                        const float btn_x = col_left + (gm.val_col_w - gm.btn_w) * 0.5f;
                        const float btn_y = row_y + (kDataRowH - kBtnH) * 0.5f;
                        auto& cell = row.grid_cells[c];
                        cell.btn_rect_dip = RectF::FromXYWH(btn_x, btn_y, gm.btn_w, kBtnH);
                        cell.card_rect_dip = cell.btn_rect_dip;
                    }
                    row.height_dip = pad_y * 2.0f + kHeaderH + kDataRowH * static_cast<float>(grid_rows);
                } else {
                    row.height_dip = kCardRowHeightDip;
                }
            } else if (row.kind == RowKind::SectionHeader && row.stack_header_buttons && !row.buttons.empty()) {
                const float header_h = row.subtitle.empty() ? kSectionHeaderHeightDip : 54.0f;
                const float btn_h = 28.0f;
                const float gap_x = 8.0f;
                const float gap_y = 6.0f;
                const float max_btn_w = (std::max)(80.0f, card_right - card_left);
                float bx = card_left;
                float by = row.top_dip + header_h + 2.0f;
                for (auto& btn : row.buttons) {
                    const float bw = (std::min)(ComputeInlineButtonWidthDip(btn), max_btn_w);
                    if (bx > card_left && bx + bw > card_right) {
                        bx = card_left;
                        by += btn_h + gap_y;
                    }
                    btn.hit_rect_dip = RectF::FromXYWH(bx, by, bw, btn_h);
                    bx += bw + gap_x;
                }
                row.height_dip = (by + btn_h + 2.0f) - row.top_dip;
            } else if (!row.buttons.empty() || !row.detail_text.empty()) {
                const bool has_inline_detail = !row.detail_text.empty();
                const size_t header_btn_cnt = has_inline_detail
                    ? (std::min)(row.header_button_count, row.buttons.size())
                    : row.buttons.size();
                const float header_h = row.height_dip;
                if (has_inline_detail) {
                    row.header_height_dip = header_h;
                }

                if (header_btn_cnt > 0u) {
                    const float btn_h = (row.kind == RowKind::SectionHeader) ? 26.0f : 30.0f;
                    const float btn_y = (row.kind == RowKind::SectionHeader && !row.subtitle.empty())
                        ? (row.top_dip + 1.0f)
                        : (row.top_dip + (header_h - btn_h) * 0.5f);
                    float right_cursor = (row.kind == RowKind::SectionHeader) ? card_right : (card_right - 12.0f);

                    const float card_w = card_right - card_left;
                    const float max_dropdown_btn_w = (std::max)(110.0f, card_w * 0.52f);
                    std::vector<float> btn_widths;
                    btn_widths.reserve(header_btn_cnt);
                    float total_btns_w = 0.0f;
                    for (size_t b = 0; b < header_btn_cnt; ++b) {
                        float bw = ComputeInlineButtonWidthDip(row.buttons[b]);
                        if (row.kind == RowKind::ActionPair && !row.exclude_from_unified_width &&
                            header_btn_cnt == 1 && !row.buttons[b].label.empty()) {
                            bw = std::clamp(bw, unified_action_pair_btn_w, max_action_pair_btn_w);
                        } else if (row.kind == RowKind::Dropdown) {
                            bw = (std::min)(bw, max_dropdown_btn_w);
                        }
                        btn_widths.push_back(bw);
                        total_btns_w += bw;
                    }
                    if (row.kind != RowKind::SectionHeader && header_btn_cnt > 1u) {
                        const float gaps_w = 6.0f * static_cast<float>(header_btn_cnt - 1u);
                        const float left_reserve = (row.is_child_row ? 26.0f : 14.0f) + 120.0f + 22.0f;
                        const float max_total_w = (std::max)(110.0f, card_w - left_reserve - gaps_w);
                        if (total_btns_w > max_total_w && total_btns_w > 0.0f) {
                            const float scale = max_total_w / total_btns_w;
                            for (float& bw : btn_widths) {
                                bw = (std::max)(48.0f, std::floor(bw * scale));
                            }
                        }
                    }

                    for (size_t b = header_btn_cnt; b > 0; --b) {
                        auto& btn = row.buttons[b - 1];
                        const float bw = btn_widths[b - 1];
                        btn.hit_rect_dip = RectF::FromXYWH(right_cursor - bw, btn_y, bw, btn_h);
                        right_cursor -= (bw + 6.0f);
                    }
                }

                if (has_inline_detail) {
                    const float note_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
                    const float note_w = (std::max)(80.0f, (card_right - note_left) - 14.0f);
                    const size_t max_lines = (std::max)(static_cast<size_t>(1), row.detail_collapsed_lines);
                    bool exceeds_collapsed = false;
                    float text_h = 0.0f;
                    row.detail_display_text = row.detail_text;

                    if (owner_ && owner_->ctx_.brushFontCache) {
                        if (auto layout = owner_->ctx_.brushFontCache->CreateTextLayout(
                                row.detail_text, core::TextFormatRole::Caption, note_w, 2000.0f, false)) {
                            layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                            DWRITE_TEXT_METRICS tm{};
                            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                                const UINT32 line_cnt = tm.lineCount;
                                exceeds_collapsed = (line_cnt > max_lines);
                                if (!row.detail_expanded && exceeds_collapsed && line_cnt > 0) {
                                    std::vector<DWRITE_LINE_METRICS> lm(line_cnt);
                                    UINT32 actual_cnt = 0;
                                    if (SUCCEEDED(layout->GetLineMetrics(lm.data(), line_cnt, &actual_cnt)) &&
                                        actual_cnt >= max_lines) {
                                        size_t sum_len = 0;
                                        float sum_h = 0.0f;
                                        for (size_t li = 0; li < max_lines; ++li) {
                                            sum_len += lm[li].length;
                                            sum_h += lm[li].height;
                                        }
                                        std::wstring base = row.detail_text.substr(
                                            0, (std::min)(sum_len, row.detail_text.size()));
                                        while (!base.empty() &&
                                               (base.back() == L'\r' || base.back() == L'\n' ||
                                                base.back() == L' ' || base.back() == L'\t')) {
                                            base.pop_back();
                                        }
                                        auto pop_utf16_char = [](std::wstring& s) {
                                            if (s.empty()) return;
                                            const wchar_t last = s.back();
                                            s.pop_back();
                                            if (!s.empty() &&
                                                last >= 0xDC00 && last <= 0xDFFF &&
                                                s.back() >= 0xD800 && s.back() <= 0xDBFF) {
                                                s.pop_back();
                                            }
                                        };
                                        std::wstring clamped = base + L"\u2026";
                                        for (int attempt = 0; attempt < 8; ++attempt) {
                                            auto test_layout = owner_->ctx_.brushFontCache->CreateTextLayout(
                                                clamped, core::TextFormatRole::Caption, note_w, 2000.0f, false);
                                            if (!test_layout) break;
                                            test_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                                            DWRITE_TEXT_METRICS ttm{};
                                            if (FAILED(test_layout->GetMetrics(&ttm)) || ttm.lineCount <= max_lines) {
                                                sum_h = ttm.height;
                                                break;
                                            }
                                            if (base.empty()) break;
                                            pop_utf16_char(base);
                                            while (!base.empty() &&
                                                   (base.back() == L' ' || base.back() == L'\t')) {
                                                base.pop_back();
                                            }
                                            clamped = base + L"\u2026";
                                        }
                                        row.detail_display_text = std::move(clamped);
                                        text_h = std::ceil(sum_h);
                                    } else {
                                        text_h = std::ceil(tm.height);
                                    }
                                } else {
                                    text_h = std::ceil(tm.height);
                                }
                            }
                        }
                    }
                    if (text_h <= 0.0f) {
                        text_h = 48.0f;
                    }

                    row.detail_text_top_dip = header_h + 9.0f;
                    row.detail_text_height_dip = text_h + 2.0f;
                    float cur_y = row.top_dip + row.detail_text_top_dip + row.detail_text_height_dip;

                    bool any_footer_btn = false;
                    constexpr float footer_btn_h = 26.0f;
                    const float footer_y = cur_y + 8.0f;
                    float bx = note_left;
                    for (size_t b = header_btn_cnt; b < row.buttons.size(); ++b) {
                        auto& btn = row.buttons[b];
                        if (btn.hide_when_detail_fits && !exceeds_collapsed && !row.detail_expanded) {
                            btn.hidden = true;
                            btn.hit_rect_dip = {};
                            continue;
                        }
                        btn.hidden = false;
                        const float bw = (std::min)(ComputeInlineButtonWidthDip(btn), note_w);
                        btn.hit_rect_dip = RectF::FromXYWH(bx, footer_y, bw, footer_btn_h);
                        bx += bw + 8.0f;
                        any_footer_btn = true;
                    }
                    if (any_footer_btn) {
                        cur_y = footer_y + footer_btn_h;
                    }
                    row.height_dip = (cur_y + 10.0f) - row.top_dip;
                }
            }

            const bool has_next_in_group =
                (i + 1 < rows_.size()) &&
                (row.kind != RowKind::SectionHeader) &&
                (rows_[i + 1].kind != RowKind::SectionHeader);
            y += row.height_dip +
                 ((row.kind == RowKind::SectionHeader)
                      ? 4.0f
                      : (has_next_in_group ? 1.0f : kCardGapDip));
        }

        content_height_dip_ = y + kContentPadBottomDip;
    }

    [[nodiscard]] HitTarget HitTestAt(PointF pt) const noexcept {
        if (!owner_) {
            return {};
        }

        const RectF local = GetLocalBounds();

        if (GetCloseButtonRectLocal().Contains(pt)) {
            return {HitTarget::Zone::CloseButton, 0, 0};
        }

        if (owner_->mode_ == DialogMode::StandaloneUninstall) {
            const RectF body_rc{18.0f, kHeaderHeightDip + 2.0f, local.Width() - 18.0f, local.Height() - 14.0f};
            const auto ul = ComputeUninstallBodyLayout(body_rc);
            if (ul.confirm_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
            }
            if (ul.cancel_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalCancelBtn, 0, 0};
            }
            if (ul.toggle_row_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalKeepConfigToggle, 0, 0};
            }
            return {};
        }

        if (owner_->active_modal_ != OverlayModalKind::None) {
            if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
                const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(local);
                if (!ahl.card_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalBackdrop, 0, 0};
                }
                if (ahl.confirm_btn_rc.Contains(pt)) {
                    if (IsActiveHoursSpanValid()) {
                        return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
                    }
                    return {};
                }
                if (ahl.cancel_btn_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalCancelBtn, 0, 0};
                }
                for (size_t c = 0; c < 2; ++c) {
                    if (ahl.wheel_rects[c].Contains(pt)) {
                        return {HitTarget::Zone::ActiveHoursWheel, c, 0};
                    }
                }
                return {};
            }

            if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
                const ColorPickerLayout cp = ComputeColorPickerLayout(local);
                if (!cp.card_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalBackdrop, 0, 0};
                }
                if (cp.apply_btn_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
                }
                if (cp.cancel_btn_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalCancelBtn, 0, 0};
                }
                if (cp.sv_rect.Inflate(4.0f, 4.0f).Contains(pt)) {
                    return {HitTarget::Zone::ColorPickerSvArea, 0, 0};
                }
                if (cp.hue_rect.Inflate(4.0f, 6.0f).Contains(pt)) {
                    return {HitTarget::Zone::ColorPickerHueBar, 0, 0};
                }
                for (size_t p = 0; p < cp.preset_rects.size(); ++p) {
                    if (cp.preset_rects[p].Inflate(2.0f, 2.0f).Contains(pt)) {
                        return {HitTarget::Zone::ColorPickerPreset, p, 0};
                    }
                }
                return {};
            }

            const RectF card_rc = GetModalCardRect(local);
            if (!card_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalBackdrop, 0, 0};
            }
            const RectF inner{
                card_rc.left + 18.0f,
                card_rc.top + 44.0f,
                card_rc.right - 18.0f,
                card_rc.bottom - 16.0f};
            if (owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
                const auto ul = ComputeUninstallBodyLayout(inner);
                if (ul.confirm_btn_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
                }
                if (ul.cancel_btn_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalCancelBtn, 0, 0};
                }
                if (ul.toggle_row_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalKeepConfigToggle, 0, 0};
                }
            } else {
                const auto sl = ComputeSimpleConfirmLayout(inner);
                if (sl.confirm_btn_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
                }
                if (sl.cancel_btn_rc.Contains(pt)) {
                    return {HitTarget::Zone::ModalCancelBtn, 0, 0};
                }
            }
            return {};
        }

        // Left navigation rail
        if (pt.x < GetSidebarWidthDip() && pt.y >= kHeaderHeightDip) {
            const auto visible_tabs = GetVisibleNavTabs();
            for (size_t i = 0; i < visible_tabs.size(); ++i) {
                if (GetNavItemRect(i).Contains(pt)) {
                    return {HitTarget::Zone::NavItem, static_cast<size_t>(visible_tabs[i]), 0};
                }
            }
            return {};
        }

        // Right content viewport
        const RectF vp = GetContentViewportRect();
        if (!vp.Contains(pt)) {
            return {};
        }

        if (HasScrollbar() && GetScrollbarTrackRect(vp).Contains(pt)) {
            return {HitTarget::Zone::ScrollbarThumb, 0, 0};
        }

        const PointF content_pt{pt.x - vp.left, pt.y - vp.top + scroll_y_dip_};
        for (size_t i = 0; i < rows_.size(); ++i) {
            const auto& row = rows_[i];
            if (content_pt.y < row.top_dip || content_pt.y > row.top_dip + row.height_dip) {
                continue;
            }

            if (row.kind == RowKind::Segmented) {
                if (!row.enabled) {
                    continue;
                }
                for (size_t s = 0; s < row.segment_rects_dip.size(); ++s) {
                    if (row.segment_rects_dip[s].Contains(content_pt)) {
                        return {HitTarget::Zone::RowSegment, i, s};
                    }
                }
            } else if (row.kind == RowKind::Toggle || row.kind == RowKind::Disclosure) {
                if (!row.enabled) {
                    continue;
                }
                const RectF card_rc{
                    kContentPadHorzDip,
                    row.top_dip,
                    vp.Width() - kContentPadHorzDip,
                    row.top_dip + row.height_dip};
                if (card_rc.Contains(content_pt)) {
                    return {HitTarget::Zone::RowToggle, i, 0};
                }
            } else if (row.kind == RowKind::PowerTimeoutGrid) {
                for (size_t c = 0; c < row.grid_cells.size(); ++c) {
                    if (row.grid_cells[c].card_rect_dip.Contains(content_pt)) {
                        return {HitTarget::Zone::GridCellButton, i, c};
                    }
                }
            } else {
                for (size_t b = 0; b < row.buttons.size(); ++b) {
                    if (!row.buttons[b].hidden && row.buttons[b].enabled &&
                        row.buttons[b].hit_rect_dip.Contains(content_pt)) {
                        return {HitTarget::Zone::RowButton, i, b};
                    }
                }
                if (row.checkable && row.enabled) {
                    const RectF card_rc{
                        kContentPadHorzDip,
                        row.top_dip,
                        vp.Width() - kContentPadHorzDip,
                        row.top_dip + row.height_dip};
                    if (card_rc.Contains(content_pt)) {
                        return {HitTarget::Zone::RowCheckbox, i, 0};
                    }
                }
            }
        }

        return {};
    }

    void ActivateHitTarget(const HitTarget& hit) {
        if (!owner_) return;

        switch (hit.zone) {
            case HitTarget::Zone::CloseButton:
                owner_->RequestCloseWithUnsavedCheck();
                return;

            case HitTarget::Zone::NavItem: {
                const auto next_tab = static_cast<NavTab>(hit.primary_index);
                owner_->RequestSwitchNavTab(next_tab);
                return;
            }

            case HitTarget::Zone::RowSegment:
                if (hit.primary_index < rows_.size()) {
                    const auto& row = rows_[hit.primary_index];
                    if (hit.secondary_index < row.segments.size() &&
                        hit.secondary_index != row.active_segment &&
                        row.on_segment_selected) {
                        auto cb = row.on_segment_selected;
                        cb(hit.secondary_index);
                    }
                }
                return;

            case HitTarget::Zone::RowToggle:
                if (hit.primary_index < rows_.size()) {
                    const auto& row = rows_[hit.primary_index];
                    if (row.enabled && row.on_toggle) {
                        const bool next_val = !row.toggle_on;
                        auto cb = row.on_toggle;
                        cb(next_val);
                    }
                }
                return;

            case HitTarget::Zone::RowCheckbox:
                if (hit.primary_index < rows_.size()) {
                    const auto& row = rows_[hit.primary_index];
                    if (row.checkable && row.enabled && row.on_check) {
                        const bool next_val = !row.checked;
                        auto cb = row.on_check;
                        cb(next_val);
                    }
                }
                return;

            case HitTarget::Zone::GridCellButton:
                if (hit.primary_index < rows_.size()) {
                    const auto& row = rows_[hit.primary_index];
                    if (hit.secondary_index < row.grid_cells.size()) {
                        const auto& cell = row.grid_cells[hit.secondary_index];
                        if (cell.on_click) {
                            const RectF vp = GetContentViewportRect();
                            const RectF local_btn_rc = cell.btn_rect_dip.Offset(
                                vp.left, vp.top - scroll_y_dip_);
                            const RectI screen_rc = LocalDipToScreenPx(local_btn_rc);
                            auto cb = cell.on_click;
                            cb(screen_rc);
                        }
                    }
                }
                return;

            case HitTarget::Zone::RowButton:
                if (hit.primary_index < rows_.size()) {
                    const auto& row = rows_[hit.primary_index];
                    if (hit.secondary_index < row.buttons.size()) {
                        const auto& btn = row.buttons[hit.secondary_index];
                        if (btn.enabled && btn.on_click) {
                            const RectF vp = GetContentViewportRect();
                            const RectF local_btn_rc = btn.hit_rect_dip.Offset(
                                vp.left, vp.top - scroll_y_dip_);
                            const RectI screen_rc = LocalDipToScreenPx(local_btn_rc);
                            auto cb = btn.on_click;
                            cb(screen_rc);
                        }
                    }
                }
                return;

            case HitTarget::Zone::ColorPickerPreset: {
                const auto& presets = (owner_->color_picker_target_ == ColorPickerTarget::AccentColor)
                    ? GetAccentColorPresets()
                    : GetSolidWallpaperPresets();
                if (hit.primary_index < presets.size()) {
                    ApplyRgbFromPickerInput(presets[hit.primary_index], nullptr);
                }
                return;
            }

            case HitTarget::Zone::ModalKeepConfigToggle:
                owner_->keep_user_config_ = !owner_->keep_user_config_;
                Invalidate();
                return;

            case HitTarget::Zone::ModalCancelBtn:
            case HitTarget::Zone::ModalBackdrop:
                if (owner_->mode_ == DialogMode::StandaloneUninstall) {
                    owner_->HideDialog(true);
                } else if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
                    owner_->RevertPendingResolutionChange();
                } else {
                    CloseActiveModal();
                }
                return;

            case HitTarget::Zone::ModalConfirmBtn:
                if (owner_->mode_ == DialogMode::StandaloneUninstall ||
                    owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
                    owner_->ExecuteConfirmedUninstall();
                } else if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
                    owner_->ConfirmPendingResolutionChange();
                } else if (owner_->active_modal_ == OverlayModalKind::RestoreDefaultsConfirm) {
                    owner_->ExecuteConfirmedRestoreDefaults();
                } else if (owner_->active_modal_ == OverlayModalKind::UpdateDeployConfirm) {
                    owner_->ExecuteConfirmedUpdateDeploy();
                } else if (owner_->active_modal_ == OverlayModalKind::WuUninstallConfirm) {
                    owner_->ExecuteConfirmedWuUninstall();
                } else if (owner_->active_modal_ == OverlayModalKind::WuRebootConfirm) {
                    owner_->ExecuteConfirmedWuPowerAction(true);
                } else if (owner_->active_modal_ == OverlayModalKind::WuShutdownConfirm) {
                    owner_->ExecuteConfirmedWuPowerAction(false);
                } else if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
                    CommitActiveHoursPickerModal();
                } else if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
                    CommitColorPickerModal();
                }
                return;

            default:
                return;
        }
    }

    // ------------------------------------------------------------------------
    // Painting Primitives
    // ------------------------------------------------------------------------

    void PaintHeaderBar(
        const ui::PaintContext& ctx,
        const RectF& local,
        std::wstring_view title_text,
        core::FluentIconGlyph icon_glyph) const {
        const RectF icon_rc{18.0f, 0.0f, 38.0f, kHeaderHeightDip};
        ctx.brushes->DrawIconGlyph(
            ctx.dc, icon_glyph, icon_rc, core::ThemeBrushRole::AccentTextFill, 16.0f);

        if (auto layout = ctx.brushes->CreateTextLayout(
                title_text,
                core::TextFormatRole::BodyStrong,
                local.Width() - 100.0f,
                kHeaderHeightDip,
                true)) {
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(44.0f, 0.0f), layout.Get(), fg);
            }
        }

        // Top-right close button
        const RectF close_rc = GetCloseButtonRectLocal();
        const bool close_hov = (hovered_.zone == HitTarget::Zone::CloseButton);
        const bool close_prs = (pressed_.zone == HitTarget::Zone::CloseButton);
        if (close_hov || close_prs) {
            const ColorRgba danger_fill = close_prs
                ? ColorRgba::FromBytes(178, 38, 26, 240)
                : ColorRgba::FromBytes(196, 43, 28, 255);
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(danger_fill)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(close_rc.left, close_rc.top, close_rc.right, close_rc.bottom),
                        6.0f,
                        6.0f),
                    br);
            }
        }
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            core::FluentIconGlyph::ChromeClose,
            close_rc,
            (close_hov || close_prs) ? core::ThemeBrushRole::White : core::ThemeBrushRole::TextPrimary,
            11.0f);
    }

    void PaintNavigationSidebar(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const {
        const auto visible_tabs = GetVisibleNavTabs();
        for (size_t vis_idx = 0; vis_idx < visible_tabs.size(); ++vis_idx) {
            const NavTab tab_id = visible_tabs[vis_idx];
            const size_t tab_raw = static_cast<size_t>(tab_id);
            const RectF rc = GetNavItemRect(vis_idx);
            const bool selected = (owner_->active_tab_ == tab_id);
            const bool hovered =
                (hovered_.zone == HitTarget::Zone::NavItem && hovered_.primary_index == tab_raw);
            const bool pressed =
                (pressed_.zone == HitTarget::Zone::NavItem && pressed_.primary_index == tab_raw);

            if (selected || hovered || pressed) {
                ColorRgba fill = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, selected ? 0.09f : (pressed ? 0.05f : 0.06f)}
                    : ColorRgba{0.0f, 0.0f, 0.0f, selected ? 0.065f : (pressed ? 0.035f : 0.045f)};
                if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, 6.0f),
                        br);
                }
            }

            if (selected) {
                if (auto* acc_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Accent)) {
                    const float ind_h = 16.0f;
                    const float ind_top = rc.Center().y - ind_h * 0.5f;
                    ctx.dc->FillRectangle(
                        D2D1::RectF(rc.left + 2.0f, ind_top, rc.left + 5.0f, ind_top + ind_h),
                        acc_br);
                }
            }

            const RectF ic_rc{rc.left + 10.0f, rc.top, rc.left + 34.0f, rc.bottom};
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                kNavTabs[tab_raw].icon,
                ic_rc,
                selected ? core::ThemeBrushRole::AccentTextFill : core::ThemeBrushRole::TextPrimary,
                15.0f);

            const std::wstring_view label = TrZhEn(kNavTabs[tab_raw].zh, kNavTabs[tab_raw].en);
            if (auto layout = ctx.brushes->CreateTextLayout(
                    label,
                    selected ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Body,
                    rc.Width() - 42.0f,
                    rc.Height(),
                    true)) {
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(rc.left + 38.0f, rc.top), layout.Get(), fg);
                }
            }
        }

        // Subtle vertical divider between sidebar and right sheet
        if (auto* sep_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
            const float sidebar_w = GetSidebarWidthDip();
            ctx.dc->FillRectangle(
                D2D1::RectF(sidebar_w - 1.0f, kHeaderHeightDip + 4.0f, sidebar_w, local.Height() - 8.0f),
                sep_br);
        }
    }

    void PaintToggleSwitch(
        const ui::PaintContext& ctx,
        const RectF& rc,
        bool is_on,
        bool is_hovered,
        bool is_dark,
        bool flat_rect = false,
        bool is_enabled = true) const {
        // Track uses FillRoundedRectangle (or FillRectangle when obscured under modal scrim);
        // circular thumb uses Segoe Fluent Icons CircleFill (0xEA3B) glyph atlas mask so scrolling
        // across 6+ toggles stays well below Adreno's ~20-curve dynamic vertex buffer cliff.
        const D2D1_RECT_F track_rc = D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom);
        const D2D1_ROUNDED_RECT track_rr = D2D1::RoundedRect(
            track_rc,
            rc.Height() * 0.5f,
            rc.Height() * 0.5f);

        if (!is_enabled) {
            const ColorRgba track_fill = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.045f};
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(track_fill)) {
                if (flat_rect) ctx.dc->FillRectangle(track_rc, br);
                else ctx.dc->FillRoundedRectangle(track_rr, br);
            }
            const ColorRgba knob_col = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.28f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.24f};
            const RectF krc = is_on
                ? RectF{rc.right - 20.0f, rc.top, rc.right, rc.bottom}
                : RectF{rc.left, rc.top, rc.left + 20.0f, rc.bottom};
            if (auto* kbr = ctx.brushes->GetOrCreateSolidBrush(knob_col)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, krc, kbr, 10.5f);
            }
            return;
        }

        if (is_on) {
            ColorRgba fill = ctx.brushes->GetBrushColor(
                is_hovered ? core::ThemeBrushRole::AccentLight : core::ThemeBrushRole::Accent);
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                if (flat_rect) ctx.dc->FillRectangle(track_rc, br);
                else ctx.dc->FillRoundedRectangle(track_rr, br);
            }
            const RectF krc{rc.right - 20.0f, rc.top, rc.right, rc.bottom};
            if (auto* kbr = ctx.brushes->GetBrush(core::ThemeBrushRole::AccentText)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, krc, kbr, 11.5f);
            }
        } else {
            const ColorRgba track_fill = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, is_hovered ? 0.17f : 0.12f}
                : ColorRgba{0.0f, 0.0f, 0.0f, is_hovered ? 0.145f : 0.10f};
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(track_fill)) {
                if (flat_rect) ctx.dc->FillRectangle(track_rc, br);
                else ctx.dc->FillRoundedRectangle(track_rr, br);
            }
            const ColorRgba knob_col = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, is_hovered ? 0.92f : 0.80f}
                : ColorRgba{1.0f, 1.0f, 1.0f, 0.98f};
            const RectF krc{rc.left, rc.top, rc.left + 20.0f, rc.bottom};
            if (auto* kbr = ctx.brushes->GetOrCreateSolidBrush(knob_col)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, krc, kbr, 10.5f);
            }
        }
    }

    void PaintInlineButton(
        const ui::PaintContext& ctx,
        const InlineActionBtn& btn,
        const RectF& rc,
        bool hovered,
        bool pressed,
        bool is_dark,
        bool flat_rect = false) const {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
            D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 5.0f, 5.0f);

        ColorRgba fill{};
        ColorRgba fg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);

        if (!btn.enabled) {
            fill = is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.04f} : ColorRgba{0.0f, 0.0f, 0.0f, 0.035f};
            fg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextDisabled);
        } else if (btn.danger && (hovered || pressed || !btn.label.empty())) {
            if (btn.label.empty()) {
                fill = hovered
                    ? ColorRgba{0.85f, 0.21f, 0.24f, pressed ? 0.28f : 0.18f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, 0.0f};
                fg = ctx.brushes->GetBrushColor(
                    hovered ? core::ThemeBrushRole::Danger : core::ThemeBrushRole::TextSecondary);
            } else {
                fill = hovered
                    ? ColorRgba{0.85f, 0.21f, 0.24f, pressed ? 0.90f : 1.0f}
                    : ColorRgba{0.85f, 0.21f, 0.24f, is_dark ? 0.22f : 0.14f};
                fg = hovered
                    ? ColorRgba{1.0f, 1.0f, 1.0f, 1.0f}
                    : ctx.brushes->GetBrushColor(core::ThemeBrushRole::Danger);
            }
        } else if (btn.accent) {
            fill = ctx.brushes->GetBrushColor(
                hovered ? core::ThemeBrushRole::AccentLight : core::ThemeBrushRole::Accent);
            if (pressed) fill.a *= 0.85f;
            fg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentText);
        } else if (btn.text_link) {
            // Zero curved primitives at rest (Adreno <=18 curve budget); subtle pill on hover/press only.
            fill = (hovered || pressed)
                ? (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, pressed ? 0.06f : 0.10f}
                           : ColorRgba{0.0f, 0.0f, 0.0f, pressed ? 0.08f : 0.055f})
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.0f};
            fg = ctx.brushes->GetBrushColor(
                hovered ? core::ThemeBrushRole::AccentLight : core::ThemeBrushRole::Accent);
        } else {
            fill = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, pressed ? 0.06f : (hovered ? 0.145f : 0.095f)}
                : ColorRgba{0.0f, 0.0f, 0.0f, pressed ? 0.105f : (hovered ? 0.082f : 0.056f)};
        }

        if (fill.a > 0.005f) {
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                if (flat_rect) {
                    ctx.dc->FillRectangle(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), br);
                } else {
                    ctx.dc->FillRoundedRectangle(rr, br);
                }
            }
        }

        auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg);
        if (!fg_br) return;

        if (btn.has_color_preview) {
            constexpr float kSwatchSizeDip = 14.0f;
            constexpr float kSwatchGapDip = 8.0f;
            const float sw_x = rc.left + 9.0f;
            const float sw_y = rc.top + (rc.Height() - kSwatchSizeDip) * 0.5f;
            // Crisp square swatch via FillRectangle (zero curved primitives)
            const ColorRgba sw_bd = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.28f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.22f};
            if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(sw_bd)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(sw_x - 1.0f, sw_y - 1.0f, sw_x + kSwatchSizeDip + 1.0f, sw_y + kSwatchSizeDip + 1.0f),
                    bbr);
            }
            const ColorRgba sw_col{btn.preview_color.r, btn.preview_color.g, btn.preview_color.b, 1.0f};
            if (auto* sbr = ctx.brushes->GetOrCreateSolidBrush(sw_col)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(sw_x, sw_y, sw_x + kSwatchSizeDip, sw_y + kSwatchSizeDip),
                    sbr);
            }
            const float text_x = sw_x + kSwatchSizeDip + kSwatchGapDip;
            const float text_w = (std::max)(8.0f, rc.right - text_x - 8.0f);
            if (auto layout = ctx.brushes->CreateTextLayout(
                    btn.label, core::TextFormatRole::Monospace, text_w, rc.Height(), true)) {
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, rc.top), layout.Get(), fg_br);
            }
            return;
        }

        if (btn.label.empty()) {
            if (btn.icon != core::FluentIconGlyph::None) {
                ctx.brushes->DrawIconGlyph(ctx.dc, btn.icon, rc, fg_br, 14.0f);
            }
            return;
        }

        if (btn.icon == core::FluentIconGlyph::None) {
            if (btn.dropdown_chevron) {
                constexpr float kChevronRightPad = 6.0f;
                constexpr float kChevronBoxW = 14.0f;
                constexpr float kChevronReserve = 22.0f;
                const RectF chev_rc{
                    rc.right - kChevronRightPad - kChevronBoxW,
                    rc.top,
                    rc.right - kChevronRightPad,
                    rc.bottom};
                auto* chev_br = btn.enabled
                    ? ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)
                    : fg_br;
                if (chev_br) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc, core::FluentIconGlyph::ChevronDown, chev_rc, chev_br, 9.5f);
                }

                const float avail_w = (std::max)(8.0f, rc.Width() - 8.0f - kChevronReserve);
                const float sym_w = rc.Width() - kChevronReserve * 2.0f;
                float draw_left = rc.left + 8.0f;
                float draw_w = avail_w;

                if (auto measure = ctx.brushes->CreateTextLayout(
                        btn.label, core::TextFormatRole::Caption, avail_w, rc.Height(), true)) {
                    DWRITE_TEXT_METRICS tm{};
                    if (sym_w >= 8.0f && SUCCEEDED(measure->GetMetrics(&tm)) && (tm.width + 1.0f) <= sym_w) {
                        draw_left = rc.left + kChevronReserve;
                        draw_w = sym_w;
                        measure->SetMaxWidth(draw_w);
                    }
                    measure->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    measure->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(draw_left, rc.top), measure.Get(), fg_br);
                }
                return;
            }

            const float text_w = (std::max)(8.0f, rc.Width() - 8.0f);
            if (auto layout = ctx.brushes->CreateTextLayout(
                    btn.label, core::TextFormatRole::Caption, text_w, rc.Height(), true)) {
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(D2D1::Point2F(rc.left + 4.0f, rc.top), layout.Get(), fg_br);
            }
            return;
        }

        constexpr float kIconBoxWidthDip = 16.0f;
        constexpr float kIconTextGapDip = 4.0f;
        const float max_text_w =
            (std::max)(8.0f, rc.Width() - 12.0f - kIconBoxWidthDip - kIconTextGapDip);
        if (auto layout = ctx.brushes->CreateTextLayout(
                btn.label, core::TextFormatRole::Caption, max_text_w, rc.Height(), true)) {
            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TEXT_METRICS tm{};
            float measured_w = max_text_w;
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                measured_w = std::clamp(
                    std::ceil(tm.widthIncludingTrailingWhitespace), 0.0f, max_text_w);
            }
            const float group_w = kIconBoxWidthDip + kIconTextGapDip + measured_w;
            const float start_x =
                rc.left + (std::max)(6.0f, std::round((rc.Width() - group_w) * 0.5f));
            const RectF ic_rc{start_x, rc.top, start_x + kIconBoxWidthDip, rc.bottom};
            ctx.brushes->DrawIconGlyph(ctx.dc, btn.icon, ic_rc, fg_br, 13.0f);
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(ic_rc.right + kIconTextGapDip, rc.top), layout.Get(), fg_br);
        }
    }

    void PaintContentViewport(
        const ui::PaintContext& ctx,
        const RectF& /*local*/,
        bool is_dark) const {
        const RectF vp = GetContentViewportRect();
        const float scale = (ctx.scale_factor > 0.0f) ? ctx.scale_factor : 1.0f;
        const auto snap_px = [scale](float dip) noexcept -> float {
            return std::round(dip * scale) / scale;
        };
        const RectF clip_vp{
            snap_px(vp.left),
            snap_px(vp.top),
            snap_px(vp.right),
            snap_px(vp.bottom),
        };
        // Pixel-snapped hardware scissor clip (at fractional DPI scales like 225%, 46 DIP = 103.5 px
        // would otherwise force Direct2D to allocate a 16 MB intermediate clip mask + 65 MB Adreno pool)
        ctx.dc->PushAxisAlignedClip(
            D2D1::RectF(clip_vp.left, clip_vp.top, clip_vp.right, clip_vp.bottom),
            D2D1_ANTIALIAS_MODE_ALIASED);

        const float ox = vp.left;
        const float oy = vp.top - scroll_y_dip_;
        const float card_left = ox + kContentPadHorzDip;
        const float card_right = ox + vp.Width() - kContentPadHorzDip;

        const bool glass = owner_->backdrop_active_;
        const ColorRgba card_fill = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, glass ? 0.062f : 0.052f}
            : (glass ? ColorRgba{1.0f, 1.0f, 1.0f, 0.72f}
                     : ColorRgba{0.0f, 0.0f, 0.0f, 0.036f});
        ID2D1SolidColorBrush* card_br = ctx.brushes->GetOrCreateSolidBrush(card_fill);
        ID2D1SolidColorBrush* text_pri = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary);
        ID2D1SolidColorBrush* text_sec = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary);

        const bool under_modal = (owner_ != nullptr && owner_->active_modal_ != OverlayModalKind::None);

        // Render 1 grouped rounded card per contiguous section block (keeps per-frame
        // curved primitive count well below Adreno's ~20-curve dynamic VB cliff).
        {
            size_t idx = 0;
            while (idx < rows_.size()) {
                if (rows_[idx].kind == RowKind::SectionHeader) {
                    ++idx;
                    continue;
                }
                size_t end_idx = idx;
                while (end_idx + 1 < rows_.size() && rows_[end_idx + 1].kind != RowKind::SectionHeader) {
                    ++end_idx;
                }
                const float g_top = oy + rows_[idx].top_dip;
                const float g_bot = oy + rows_[end_idx].top_dip + rows_[end_idx].height_dip;
                if (g_bot > vp.top && g_top < vp.bottom && card_br) {
                    const D2D1_RECT_F group_rc = D2D1::RectF(card_left, g_top, card_right, g_bot);
                    if (under_modal) {
                        ctx.dc->FillRectangle(group_rc, card_br);
                    } else {
                        const D2D1_ROUNDED_RECT group_rr =
                            D2D1::RoundedRect(group_rc, kCardRadiusDip, kCardRadiusDip);
                        ctx.dc->FillRoundedRectangle(group_rr, card_br);
                    }
                }
                idx = end_idx + 1;
            }
        }

        const ColorRgba sep_col = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.055f};
        ID2D1SolidColorBrush* row_sep_br = ctx.brushes->GetOrCreateSolidBrush(sep_col);

        for (size_t i = 0; i < rows_.size(); ++i) {
            const auto& row = rows_[i];
            const float row_top = oy + row.top_dip;
            const float row_bot = row_top + row.height_dip;
            if (row_bot <= vp.top || row_top >= vp.bottom) {
                continue;
            }

            if (row.kind == RowKind::SectionHeader) {
                float right_limit = card_right;
                for (size_t b = 0; b < row.buttons.size(); ++b) {
                    const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                    if (!row.stack_header_buttons) {
                        right_limit = (std::min)(right_limit, brc.left - 8.0f);
                    }
                    const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                      hovered_.primary_index == i && hovered_.secondary_index == b);
                    const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                      pressed_.primary_index == i && pressed_.secondary_index == b);
                    PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
                }

                if (row.subtitle.empty()) {
                    const float title_h = row.stack_header_buttons ? kSectionHeaderHeightDip : row.height_dip;
                    if (text_pri) {
                        if (auto layout = ctx.brushes->CreateTextLayout(
                                row.title,
                                core::TextFormatRole::BodyStrong,
                                (std::max)(40.0f, right_limit - card_left),
                                title_h,
                                true)) {
                            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                            ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 2.0f, row_top), layout.Get(), text_pri);
                        }
                    }
                } else {
                    if (text_pri) {
                        if (auto layout = ctx.brushes->CreateTextLayout(
                                row.title,
                                core::TextFormatRole::BodyStrong,
                                (std::max)(40.0f, right_limit - card_left),
                                22.0f,
                                true)) {
                            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                            ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 2.0f, row_top + 2.0f), layout.Get(), text_pri);
                        }
                    }
                    if (text_sec) {
                        if (auto slayout = ctx.brushes->CreateTextLayout(
                                row.subtitle,
                                core::TextFormatRole::Caption,
                                (std::max)(40.0f, card_right - card_left - 4.0f),
                                18.0f,
                                true)) {
                            slayout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                            slayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                            ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 2.0f, row_top + 33.0f), slayout.Get(), text_sec);
                        }
                    }
                }
                continue;
            }

            if (i > 0 && rows_[i - 1].kind != RowKind::SectionHeader && row_sep_br) {
                const float sep_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
                ctx.dc->FillRectangle(
                    D2D1::RectF(sep_left, row_top - 1.0f, card_right - 14.0f, row_top),
                    row_sep_br);
            }

            if (row.kind == RowKind::EmptyHint) {
                const float hint_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
                if (text_sec) {
                    if (auto layout = ctx.brushes->CreateTextLayout(
                            row.title,
                            core::TextFormatRole::Caption,
                            (std::max)(40.0f, (card_right - hint_left) - 14.0f),
                            row.height_dip,
                            true)) {
                        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(D2D1::Point2F(hint_left, row_top), layout.Get(), text_sec);
                    }
                }
                continue;
            }

            if (row.kind == RowKind::ButtonStrip) {
                if (text_pri && !row.title.empty()) {
                    if (auto layout = ctx.brushes->CreateTextLayout(
                            row.title,
                            core::TextFormatRole::Body,
                            (std::max)(40.0f, (card_right - card_left) - 28.0f),
                            24.0f,
                            true)) {
                        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 14.0f, row_top + 4.0f), layout.Get(), text_pri);
                    }
                }
                for (size_t b = 0; b < row.buttons.size(); ++b) {
                    const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                    const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                      hovered_.primary_index == i && hovered_.secondary_index == b);
                    const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                      pressed_.primary_index == i && pressed_.secondary_index == b);
                    PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
                }
                continue;
            }

            if (row.kind == RowKind::TagChips) {
                const float text_w = (std::max)(40.0f, (card_right - card_left) - 28.0f);
                if (text_pri) {
                    if (auto layout = ctx.brushes->CreateTextLayout(
                            row.title, core::TextFormatRole::Body, text_w, 20.0f, true)) {
                        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(card_left + 14.0f, row_top + 10.0f),
                            layout.Get(),
                            text_pri);
                    }
                }
                if (row.buttons.empty()) {
                    if (text_sec && !row.subtitle.empty()) {
                        if (auto layout = ctx.brushes->CreateTextLayout(
                                row.subtitle, core::TextFormatRole::Caption, text_w, 18.0f, true)) {
                            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(card_left + 14.0f, row_top + 32.0f),
                                layout.Get(),
                                text_sec);
                        }
                    }
                } else {
                    for (size_t b = 0; b < row.buttons.size(); ++b) {
                        const auto& chip = row.buttons[b];
                        const RectF crc = chip.hit_rect_dip.Offset(ox, oy);
                        const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                          hovered_.primary_index == i && hovered_.secondary_index == b);
                        const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                          pressed_.primary_index == i && pressed_.secondary_index == b);

                        const float r_pill = crc.Height() * 0.5f;
                        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                            D2D1::RectF(crc.left, crc.top, crc.right, crc.bottom),
                            r_pill,
                            r_pill);

                        ColorRgba chip_bg = is_dark
                            ? (prs ? ColorRgba{1.0f, 1.0f, 1.0f, 0.16f}
                                   : (hov ? ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                                          : ColorRgba{1.0f, 1.0f, 1.0f, 0.07f}))
                            : (prs ? ColorRgba{0.0f, 0.0f, 0.0f, 0.12f}
                                   : (hov ? ColorRgba{0.0f, 0.0f, 0.0f, 0.08f}
                                          : ColorRgba{0.0f, 0.0f, 0.0f, 0.045f}));
                        if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(chip_bg)) {
                            if (under_modal) {
                                ctx.dc->FillRectangle(D2D1::RectF(crc.left, crc.top, crc.right, crc.bottom), bg_br);
                            } else {
                                ctx.dc->FillRoundedRectangle(rr, bg_br);
                            }
                        }

                        const float close_w = 18.0f;
                        const float label_x = crc.left + 10.0f;
                        const float label_w = (std::max)(12.0f, crc.Width() - 10.0f - close_w - 4.0f);
                        if (text_pri) {
                            if (auto layout = ctx.brushes->CreateTextLayout(
                                    chip.label, core::TextFormatRole::Caption, label_w, crc.Height(), true)) {
                                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                                ctx.dc->DrawTextLayout(
                                    D2D1::Point2F(label_x, crc.top),
                                    layout.Get(),
                                    text_pri);
                            }
                        }

                        const RectF x_rc = RectF::FromXYWH(
                            crc.right - close_w - 4.0f,
                            crc.top,
                            close_w,
                            crc.Height());
                        ID2D1SolidColorBrush* x_br = hov
                            ? ctx.brushes->GetBrush(core::ThemeBrushRole::Danger)
                            : text_sec;
                        if (x_br) {
                            ctx.brushes->DrawIconGlyph(
                                ctx.dc,
                                core::FluentIconGlyph::Cancel,
                                x_rc,
                                x_br,
                                9.5f);
                        }
                    }
                }
                continue;
            }

            if (row.kind == RowKind::PowerTimeoutGrid) {
                const float pad_x = 14.0f;
                const float pad_y = 8.0f;
                const float inner_left = card_left + pad_x;
                const float inner_right = card_right - pad_x;
                const float inner_w = (std::max)(180.0f, inner_right - inner_left);

                if (row.grid_cells.size() >= 2u && (row.grid_cells.size() % 2u) == 0u) {
                    const size_t grid_rows = row.grid_cells.size() / 2u;
                    constexpr float kHeaderH = 30.0f;
                    constexpr float kDataRowH = 44.0f;
                    const PowerGridMetrics gm = ComputePowerGridMetrics(inner_w);
                    const float header_y = row_top + pad_y;

                    // Column headers: "使用电池" | "接通电源"
                    if (text_sec) {
                        constexpr float kIconBoxW = 18.0f;
                        constexpr float kIconGap = 4.0f;
                        for (size_t col_idx = 0; col_idx < 2u; ++col_idx) {
                            const auto& hdr_cell = row.grid_cells[col_idx];
                            const float col_left =
                                inner_left + gm.label_col_w + static_cast<float>(col_idx) * (gm.val_col_w + gm.col_gap);
                            const float text_est = EstimateTextWidthDip(hdr_cell.group_label);
                            const bool has_icon = (hdr_cell.group_icon != core::FluentIconGlyph::None);
                            const float icon_stride = has_icon ? (kIconBoxW + kIconGap) : 0.0f;
                            const float group_w = (std::min)(gm.val_col_w, icon_stride + text_est);
                            float cur_x = col_left + (std::max)(0.0f, (gm.val_col_w - group_w) * 0.5f);
                            if (has_icon) {
                                ctx.brushes->DrawIconGlyph(
                                    ctx.dc,
                                    hdr_cell.group_icon,
                                    RectF::FromXYWH(cur_x, header_y, kIconBoxW, kHeaderH),
                                    text_sec,
                                    13.0f);
                                cur_x += icon_stride;
                            }
                            const float lbl_w = (std::max)(24.0f, col_left + gm.val_col_w - cur_x);
                            if (auto glayout = ctx.brushes->CreateTextLayout(
                                    hdr_cell.group_label, core::TextFormatRole::Caption, lbl_w, kHeaderH, true)) {
                                glayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                                ctx.dc->DrawTextLayout(D2D1::Point2F(cur_x, header_y), glayout.Get(), text_sec);
                            }
                        }
                    }

                    // Hairline dividers between header and each data row (FillRectangle: zero stroke tessellation)
                    if (row_sep_br) {
                        for (size_t r_idx = 0; r_idx < grid_rows; ++r_idx) {
                            const float div_y = header_y + kHeaderH + static_cast<float>(r_idx) * kDataRowH;
                            ctx.dc->FillRectangle(D2D1::RectF(inner_left, div_y, inner_right, div_y + 1.0f), row_sep_br);
                        }
                    }

                    // Left row headers ("电源模式" / "在以下时间后关闭屏幕" / "在以下时间后进入睡眠") + aligned dropdown buttons
                    for (size_t r_idx = 0; r_idx < grid_rows; ++r_idx) {
                        const float r_y = header_y + kHeaderH + static_cast<float>(r_idx) * kDataRowH;
                        const auto& row_hdr_cell = row.grid_cells[r_idx * 2u];
                        if (text_pri) {
                            if (auto rlayout = ctx.brushes->CreateTextLayout(
                                    row_hdr_cell.label,
                                    core::TextFormatRole::Body,
                                    (std::max)(40.0f, gm.label_col_w - 10.0f),
                                    kDataRowH,
                                    true)) {
                                rlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                                ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, r_y), rlayout.Get(), text_pri);
                            }
                        }
                        for (size_t col_idx = 0; col_idx < 2u; ++col_idx) {
                            const size_t c = r_idx * 2u + col_idx;
                            const auto& cell = row.grid_cells[c];
                            const RectF brc = cell.btn_rect_dip.Offset(ox, oy);
                            const bool hov = (hovered_.zone == HitTarget::Zone::GridCellButton &&
                                              hovered_.primary_index == i && hovered_.secondary_index == c);
                            const bool prs = (pressed_.zone == HitTarget::Zone::GridCellButton &&
                                              pressed_.primary_index == i && pressed_.secondary_index == c);
                            InlineActionBtn combo_visual{};
                            combo_visual.label = cell.value_label;
                            combo_visual.dropdown_chevron = true;
                            PaintInlineButton(ctx, combo_visual, brc, hov, prs, is_dark, under_modal);
                        }
                    }
                }
                continue;
            }

            // Compute right-hand control left boundary so title/subtitle never overlap controls
            float right_ctrl_left = card_right - 14.0f;
            if (row.kind == RowKind::Segmented && !row.segment_rects_dip.empty()) {
                const RectF first_seg = row.segment_rects_dip.front().Offset(ox, oy);
                const RectF last_seg = row.segment_rects_dip.back().Offset(ox, oy);
                right_ctrl_left = first_seg.left - 12.0f;

                const D2D1_RECT_F track_rc = D2D1::RectF(
                    first_seg.left - 3.0f,
                    first_seg.top - 2.0f,
                    last_seg.right + 3.0f,
                    last_seg.bottom + 2.0f);
                const D2D1_ROUNDED_RECT track_rr = D2D1::RoundedRect(track_rc, 6.0f, 6.0f);
                const ColorRgba track_col = is_dark
                    ? ColorRgba{0.0f, 0.0f, 0.0f, 0.26f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, 0.055f};
                if (auto* tbr = ctx.brushes->GetOrCreateSolidBrush(track_col)) {
                    if (under_modal) ctx.dc->FillRectangle(track_rc, tbr);
                    else ctx.dc->FillRoundedRectangle(track_rr, tbr);
                }

                for (size_t s = 0; s < row.segment_rects_dip.size(); ++s) {
                    const RectF src = row.segment_rects_dip[s].Offset(ox, oy);
                    const bool active = (s == row.active_segment);
                    const bool hov = (hovered_.zone == HitTarget::Zone::RowSegment &&
                                      hovered_.primary_index == i && hovered_.secondary_index == s);
                    if (active || (hov && row.enabled)) {
                        ColorRgba seg_fill = active
                            ? ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent)
                            : (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.08f}
                                       : ColorRgba{0.0f, 0.0f, 0.0f, 0.06f});
                        if (active && !row.enabled) {
                            seg_fill.a *= 0.42f;
                        }
                        if (auto* sbr = ctx.brushes->GetOrCreateSolidBrush(seg_fill)) {
                            const D2D1_RECT_F seg_rc = D2D1::RectF(src.left, src.top, src.right, src.bottom);
                            if (under_modal) {
                                ctx.dc->FillRectangle(seg_rc, sbr);
                            } else {
                                ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(seg_rc, 5.0f, 5.0f), sbr);
                            }
                        }
                    }

                    if (auto slayout = ctx.brushes->CreateTextLayout(
                            row.segments[s],
                            active ? core::TextFormatRole::Caption : core::TextFormatRole::Caption,
                            src.Width(),
                            src.Height(),
                            true)) {
                        slayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        slayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        const core::ThemeBrushRole seg_fg_role = !row.enabled
                            ? core::ThemeBrushRole::TextDisabled
                            : (active ? core::ThemeBrushRole::AccentText : core::ThemeBrushRole::TextPrimary);
                        auto* sfg = ctx.brushes->GetBrush(seg_fg_role);
                        if (sfg) {
                            ctx.dc->DrawTextLayout(D2D1::Point2F(src.left, src.top), slayout.Get(), sfg);
                        }
                    }
                }
            } else if (row.kind == RowKind::Toggle) {
                const RectF trc = row.toggle_rect_dip.Offset(ox, oy);
                right_ctrl_left = trc.left - 12.0f;
                const bool hov = row.enabled &&
                    (hovered_.zone == HitTarget::Zone::RowToggle && hovered_.primary_index == i);
                PaintToggleSwitch(ctx, trc, row.toggle_on, hov, is_dark, under_modal, row.enabled);
            } else if (row.kind == RowKind::Disclosure) {
                const bool hov = row.enabled &&
                    (hovered_.zone == HitTarget::Zone::RowToggle && hovered_.primary_index == i);
                const bool prs = row.enabled &&
                    (pressed_.zone == HitTarget::Zone::RowToggle && pressed_.primary_index == i);
                if (hov || prs) {
                    const ColorRgba row_wash = is_dark
                        ? ColorRgba{1.0f, 1.0f, 1.0f, prs ? 0.06f : 0.04f}
                        : ColorRgba{0.0f, 0.0f, 0.0f, prs ? 0.055f : 0.032f};
                    if (auto* wbr = ctx.brushes->GetOrCreateSolidBrush(row_wash)) {
                        const D2D1_RECT_F wash_rc = D2D1::RectF(card_left, row_top, card_right, row_bot);
                        if (under_modal) {
                            ctx.dc->FillRectangle(wash_rc, wbr);
                        } else {
                            ctx.dc->FillRoundedRectangle(
                                D2D1::RoundedRect(wash_rc, kCardRadiusDip, kCardRadiusDip), wbr);
                        }
                    }
                }
                constexpr float kChevronBoxW = 20.0f;
                const RectF chev_rc{
                    card_right - 14.0f - kChevronBoxW,
                    row_top,
                    card_right - 14.0f,
                    row_bot};
                right_ctrl_left = chev_rc.left - 10.0f;
                if (auto* chev_br = hov ? text_pri : text_sec) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        row.toggle_on ? core::FluentIconGlyph::ChevronUp : core::FluentIconGlyph::ChevronDown,
                        chev_rc,
                        chev_br,
                        11.5f);
                }
            } else if (!row.buttons.empty()) {
                const bool has_inline_detail =
                    (row.header_height_dip > 0.0f && !row.detail_display_text.empty());
                const size_t header_btn_cnt = has_inline_detail
                    ? (std::min)(row.header_button_count, row.buttons.size())
                    : row.buttons.size();
                for (size_t b = 0; b < row.buttons.size(); ++b) {
                    if (row.buttons[b].hidden) {
                        continue;
                    }
                    const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                    if (b < header_btn_cnt) {
                        right_ctrl_left = (std::min)(right_ctrl_left, brc.left - 10.0f);
                    }
                    const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                      hovered_.primary_index == i && hovered_.secondary_index == b);
                    const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                      pressed_.primary_index == i && pressed_.secondary_index == b);
                    PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
                }
            }

            // Left title + optional checkbox + optional badge + optional subtitle
            float text_x = card_left + (row.is_child_row ? 26.0f : 14.0f);
            if (row.checkable) {
                const bool hov_cb = row.enabled &&
                    (hovered_.zone == HitTarget::Zone::RowCheckbox && hovered_.primary_index == i);
                const bool prs_cb = row.enabled &&
                    (pressed_.zone == HitTarget::Zone::RowCheckbox && pressed_.primary_index == i);
                if (hov_cb || prs_cb) {
                    const ColorRgba row_wash = is_dark
                        ? ColorRgba{1.0f, 1.0f, 1.0f, prs_cb ? 0.055f : 0.032f}
                        : ColorRgba{0.0f, 0.0f, 0.0f, prs_cb ? 0.048f : 0.026f};
                    if (auto* wbr = ctx.brushes->GetOrCreateSolidBrush(row_wash)) {
                        const D2D1_RECT_F wash_rc = D2D1::RectF(card_left, row_top, card_right, row_bot);
                        ctx.dc->FillRectangle(wash_rc, wbr);
                    }
                }
                const RectF cb_rc = row.checkbox_rect_dip.Offset(ox, oy);
                ui::DrawItemCheckBox(
                    ctx,
                    cb_rc,
                    row.checked ? ui::ItemCheckBoxState::Checked : ui::ItemCheckBoxState::Unchecked,
                    hov_cb,
                    row.enabled ? 1.0f : 0.45f);
                text_x = card_left + 42.0f;
            } else if (row.alert_tone != 0u) {
                const RectF icon_rc = RectF::FromXYWH(card_left + 14.0f, row_top, 18.0f, row.height_dip);
                const core::ThemeBrushRole icon_role =
                    (row.alert_tone == 2u) ? core::ThemeBrushRole::Danger : core::ThemeBrushRole::Warning;
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::Warning, icon_rc, icon_role, 15.0f);
                text_x = card_left + 40.0f;
            }
            const float avail_text_w = (std::max)(40.0f, right_ctrl_left - text_x);
            auto* text_dis = row.enabled ? nullptr : ctx.brushes->GetBrush(core::ThemeBrushRole::TextDisabled);
            auto* row_title_br = row.enabled ? text_pri : (text_dis ? text_dis : text_sec);
            auto* row_sub_br = row.enabled ? text_sec : (text_dis ? text_dis : text_sec);

            constexpr float kBadgeGapDip = 8.0f;
            constexpr float kBadgePadXDip = 7.0f;
            constexpr float kBadgeHeightDip = 18.0f;
            constexpr float kMinTitleWithBadgeDip = 80.0f;
            bool show_badge = false;
            float badge_w = 0.0f;
            if (!row.badge_text.empty()) {
                float measured_badge_text_w =
                    EstimateTextWidthDip(row.badge_text, 6.8f, core::TextFormatRole::Caption);
                if (auto mlayout = ctx.brushes->CreateTextLayout(
                        row.badge_text, core::TextFormatRole::Caption, 400.0f, kBadgeHeightDip, false)) {
                    DWRITE_TEXT_METRICS btm{};
                    if (SUCCEEDED(mlayout->GetMetrics(&btm))) {
                        measured_badge_text_w = std::ceil(btm.widthIncludingTrailingWhitespace);
                    }
                }
                const float desired_badge_w = (std::max)(34.0f, measured_badge_text_w + kBadgePadXDip * 2.0f);
                const float max_badge_w = avail_text_w - kMinTitleWithBadgeDip - kBadgeGapDip;
                if (max_badge_w >= 34.0f) {
                    badge_w = (std::min)(desired_badge_w, max_badge_w);
                    show_badge = true;
                }
            }

            const bool has_inline_detail =
                (row.header_height_dip > 0.0f && !row.detail_display_text.empty());
            const float band_h = has_inline_detail ? row.header_height_dip : row.height_dip;
            const float title_max_w = show_badge
                ? (std::max)(40.0f, avail_text_w - badge_w - kBadgeGapDip)
                : avail_text_w;
            const bool has_subtitle = !row.subtitle.empty();
            const float title_y = has_subtitle
                ? (row_top + std::floor((band_h - 41.0f) * 0.5f))
                : row_top;
            const float title_h = has_subtitle ? 22.0f : band_h;
            const float badge_y = has_subtitle
                ? (title_y + (22.0f - kBadgeHeightDip) * 0.5f)
                : (row_top + (band_h - kBadgeHeightDip) * 0.5f);

            float title_used_w = 0.0f;
            if (row_title_br) {
                if (auto tlayout = ctx.brushes->CreateTextLayout(
                        row.title,
                        core::TextFormatRole::Body,
                        title_max_w,
                        title_h,
                        true)) {
                    tlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    tlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, title_y), tlayout.Get(), row_title_br);
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(tlayout->GetMetrics(&tm))) {
                        title_used_w = (std::min)(title_max_w, std::ceil(tm.widthIncludingTrailingWhitespace));
                    }
                }
            }

            if (show_badge) {
                const float bx = text_x + title_used_w + kBadgeGapDip;
                const float clamped_bw = (std::min)(badge_w, right_ctrl_left - bx);
                if (clamped_bw >= 24.0f) {
                    const RectF badge_rc = RectF::FromXYWH(bx, badge_y, clamped_bw, kBadgeHeightDip);
                    ColorRgba badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
                    badge_bg.a = is_dark ? 0.20f : 0.14f;
                    if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(badge_bg)) {
                        if (under_modal) {
                            ctx.dc->FillRectangle(
                                D2D1::RectF(badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom),
                                bbr);
                        } else {
                            ctx.dc->FillRoundedRectangle(
                                D2D1::RoundedRect(
                                    D2D1::RectF(badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom),
                                    4.0f,
                                    4.0f),
                                bbr);
                        }
                    }
                    constexpr float kInnerPadDip = 4.0f;
                    const float inner_w = (std::max)(1.0f, clamped_bw - kInnerPadDip * 2.0f);
                    if (auto blayout = ctx.brushes->CreateTextLayout(
                            row.badge_text, core::TextFormatRole::Caption, inner_w, kBadgeHeightDip, true)) {
                        blayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        blayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        if (auto* afg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(badge_rc.left + kInnerPadDip, badge_rc.top), blayout.Get(), afg);
                        }
                    }
                }
            }

            if (has_subtitle && row_sub_br) {
                const float sub_y = title_y + 23.0f;
                if (auto slayout = ctx.brushes->CreateTextLayout(
                        row.subtitle, core::TextFormatRole::Caption, avail_text_w, 18.0f, true)) {
                    slayout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    slayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, sub_y), slayout.Get(), row_sub_br);
                }
            }

            if (row.progress_ratio >= 0.0f) {
                const float bar_left = card_left + 14.0f;
                const float bar_right = card_right - 14.0f;
                const float bar_w = (std::max)(0.0f, bar_right - bar_left);
                const float bar_top = (row_top + band_h) - 7.0f;
                const float bar_bot = (row_top + band_h) - 4.0f;
                const ColorRgba track_col = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, 0.09f};
                // Thin 3 DIP progress bar uses FillRectangle (0 curved primitives per Design.md §4.2)
                if (auto* tbr = ctx.brushes->GetOrCreateSolidBrush(track_col)) {
                    ctx.dc->FillRectangle(D2D1::RectF(bar_left, bar_top, bar_right, bar_bot), tbr);
                }
                const float fill_w = bar_w * std::clamp(row.progress_ratio, 0.0f, 1.0f);
                if (fill_w > 1.0f) {
                    if (auto* abr = ctx.brushes->GetBrush(core::ThemeBrushRole::Accent)) {
                        ctx.dc->FillRectangle(D2D1::RectF(bar_left, bar_top, bar_left + fill_w, bar_bot), abr);
                    }
                }
            }

            if (has_inline_detail) {
                const float note_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
                const float note_w = (std::max)(80.0f, (card_right - note_left) - 14.0f);
                const ColorRgba inner_sep = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, 0.055f};
                if (auto* sbr = ctx.brushes->GetOrCreateSolidBrush(inner_sep)) {
                    ctx.dc->FillRectangle(
                        D2D1::RectF(note_left, row_top + band_h, card_right - 14.0f, row_top + band_h + 1.0f),
                        sbr);
                }
                if (text_sec) {
                    if (auto dlayout = ctx.brushes->CreateTextLayout(
                            row.detail_display_text,
                            core::TextFormatRole::Caption,
                            note_w,
                            row.detail_text_height_dip + 4.0f,
                            false)) {
                        dlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(note_left, row_top + row.detail_text_top_dip),
                            dlayout.Get(),
                            text_sec);
                    }
                }
            }
        }

        // Right scrollbar thumb
        if (HasScrollbar()) {
            scrollbar_.Paint(
                ctx,
                GetScrollbarTrackRect(vp),
                content_height_dip_,
                vp.Height(),
                scroll_y_dip_,
                vp.right,
                ui::ScrollbarStyle::kFlyoutRightInsetDip,
                28.0f);
        }

        ctx.dc->PopAxisAlignedClip();
    }

    void PaintUninstallCardBody(
        const ui::PaintContext& ctx,
        const RectF& body_rc,
        bool is_dark) const {
        const auto ul = ComputeUninstallBodyLayout(body_rc);

        const std::wstring_view desc = TrZhEn(
            L"即将停止 LiteShell 并自动恢复 Windows 原生桌面与任务栏 (explorer.exe)。继续执行需要管理员提权。",
            L"This will stop LiteShell and restore native Windows Explorer (explorer.exe). Administrator permission is required.");
        if (auto dlayout = ctx.brushes->CreateTextLayout(
                desc,
                core::TextFormatRole::Body,
                body_rc.Width(),
                (std::max)(36.0f, ul.toggle_row_rc.top - body_rc.top - 6.0f),
                false)) {
            dlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(body_rc.left, body_rc.top), dlayout.Get(), fg);
            }
        }

        // Keep user config row
        const ColorRgba row_bg = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.04f};
        if (auto* rbr = ctx.brushes->GetOrCreateSolidBrush(row_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(
                        ul.toggle_row_rc.left,
                        ul.toggle_row_rc.top,
                        ul.toggle_row_rc.right,
                        ul.toggle_row_rc.bottom),
                    6.0f,
                    6.0f),
                rbr);
        }

        const std::wstring_view keep_lbl = TrZhEn(
            L"保留个人配置文件与固定项 (config / pinned)",
            L"Keep personal TOML configs & pinned items");
        if (auto klayout = ctx.brushes->CreateTextLayout(
                keep_lbl,
                core::TextFormatRole::Body,
                (std::max)(40.0f, ul.toggle_pill_rc.left - ul.toggle_row_rc.left - 18.0f),
                ul.toggle_row_rc.Height(),
                true)) {
            klayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(ul.toggle_row_rc.left + 12.0f, ul.toggle_row_rc.top),
                    klayout.Get(),
                    fg);
            }
        }

        PaintToggleSwitch(
            ctx,
            ul.toggle_pill_rc,
            owner_->keep_user_config_,
            hovered_.zone == HitTarget::Zone::ModalKeepConfigToggle,
            is_dark);

        InlineActionBtn cancel_b{};
        cancel_b.label = std::wstring(Tr(StringId::RunDialogCancel));
        PaintInlineButton(
            ctx,
            cancel_b,
            ul.cancel_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalCancelBtn,
            pressed_.zone == HitTarget::Zone::ModalCancelBtn,
            is_dark);

        InlineActionBtn confirm_b{};
        confirm_b.label = std::wstring(TrZhEn(L"确认卸载", L"Uninstall"));
        confirm_b.icon = core::FluentIconGlyph::Delete;
        confirm_b.danger = true;
        PaintInlineButton(
            ctx,
            confirm_b,
            ul.confirm_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
            pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
            is_dark);
    }

    void PaintSimpleConfirmBody(
        const ui::PaintContext& ctx,
        const RectF& body_rc,
        std::wstring_view desc_text,
        std::wstring_view cancel_label,
        std::wstring_view confirm_label,
        core::FluentIconGlyph confirm_icon,
        bool confirm_danger,
        bool confirm_accent,
        bool is_dark) const {
        const auto sl = ComputeSimpleConfirmLayout(body_rc);

        if (auto dlayout = ctx.brushes->CreateTextLayout(
                desc_text,
                core::TextFormatRole::Body,
                body_rc.Width(),
                (std::max)(36.0f, sl.confirm_btn_rc.top - body_rc.top - 8.0f),
                false)) {
            dlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(body_rc.left, body_rc.top), dlayout.Get(), fg);
            }
        }

        InlineActionBtn cancel_b{};
        cancel_b.label.assign(cancel_label);
        PaintInlineButton(
            ctx,
            cancel_b,
            sl.cancel_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalCancelBtn,
            pressed_.zone == HitTarget::Zone::ModalCancelBtn,
            is_dark);

        InlineActionBtn confirm_b{};
        confirm_b.label.assign(confirm_label);
        confirm_b.icon = confirm_icon;
        confirm_b.danger = confirm_danger;
        confirm_b.accent = confirm_accent;
        PaintInlineButton(
            ctx,
            confirm_b,
            sl.confirm_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
            pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
            is_dark);
    }

    void PaintColorPickerModal(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const {
        const ColorPickerLayout cp = ComputeColorPickerLayout(local);
        const RectF& card = cp.card_rc;

        // 12 DIP rounded Fluent modal card (single FillRoundedRectangle; zero extra outer rim curve)
        const ColorRgba card_bg = is_dark
            ? ColorRgba{0.15f, 0.15f, 0.17f, 0.99f}
            : ColorRgba{0.985f, 0.985f, 0.992f, 0.99f};
        if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(card.left, card.top, card.right, card.bottom),
                    12.0f,
                    12.0f),
                cbr);
        }

        // 1. Header title + live color preview swatch
        const std::wstring_view title =
            (owner_->color_picker_target_ == ColorPickerTarget::SolidWallpaper)
                ? TrZhEn(L"选择背景纯色", L"Choose background color")
                : TrZhEn(L"选择主题色", L"Choose accent color");
        if (auto hlayout = ctx.brushes->CreateTextLayout(
                title, core::TextFormatRole::Subtitle, cp.title_rc.Width(), cp.title_rc.Height(), true)) {
            hlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(cp.title_rc.left, cp.title_rc.top), hlayout.Get(), fg);
            }
        }

        const ColorRgba cur_opaque{picker_current_color_.r, picker_current_color_.g, picker_current_color_.b, 1.0f};
        const ColorRgba frame_bd = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.22f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.16f};
        // Crisp FillRectangle preview swatch (zero curved primitives)
        if (auto* pbbr = ctx.brushes->GetOrCreateSolidBrush(frame_bd)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(
                    cp.preview_rc.left - 1.0f,
                    cp.preview_rc.top - 1.0f,
                    cp.preview_rc.right + 1.0f,
                    cp.preview_rc.bottom + 1.0f),
                pbbr);
        }
        if (auto* pbr = ctx.brushes->GetOrCreateSolidBrush(cur_opaque)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(cp.preview_rc.left, cp.preview_rc.top, cp.preview_rc.right, cp.preview_rc.bottom),
                pbr);
        }

        // 2. 2D Saturation x Value (SV) Gradient Square via pure FillRectangle GPU quad path
        const D2D1_RECT_F sv_rc = D2D1::RectF(cp.sv_rect.left, cp.sv_rect.top, cp.sv_rect.right, cp.sv_rect.bottom);
        {
            if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(frame_bd)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(sv_rc.left - 1.0f, sv_rc.top - 1.0f, sv_rc.right + 1.0f, sv_rc.bottom + 1.0f),
                    bbr);
            }

            const ColorRgba pure_hue = HsvToRgb(picker_h_, 1.0f, 1.0f);
            const D2D1_GRADIENT_STOP h_stops[2] = {
                {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)},
                {1.0f, D2D1::ColorF(pure_hue.r, pure_hue.g, pure_hue.b, 1.0f)},
            };
            Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> h_col;
            if (SUCCEEDED(ctx.dc->CreateGradientStopCollection(
                    h_stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &h_col))) {
                Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> h_br;
                if (SUCCEEDED(ctx.dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(sv_rc.left, sv_rc.top),
                            D2D1::Point2F(sv_rc.right, sv_rc.top)),
                        h_col.Get(),
                        &h_br))) {
                    ctx.dc->FillRectangle(sv_rc, h_br.Get());
                }
            }

            if (!picker_v_stops_) {
                const D2D1_GRADIENT_STOP v_stops[2] = {
                    {0.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f)},
                    {1.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f)},
                };
                ctx.dc->CreateGradientStopCollection(
                    v_stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &picker_v_stops_);
            }
            if (picker_v_stops_) {
                Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> v_br;
                if (SUCCEEDED(ctx.dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(sv_rc.left, sv_rc.top),
                            D2D1::Point2F(sv_rc.left, sv_rc.bottom)),
                        picker_v_stops_.Get(),
                        &v_br))) {
                    ctx.dc->FillRectangle(sv_rc, v_br.Get());
                }
            }

            // SV circular thumb via Segoe Fluent Icons CircleFill (0xEA3B) glyph atlas (0 curved primitives)
            const float tx = cp.sv_rect.left + std::clamp(picker_s_, 0.0f, 1.0f) * cp.sv_rect.Width();
            const float ty = cp.sv_rect.top + (1.0f - std::clamp(picker_v_, 0.0f, 1.0f)) * cp.sv_rect.Height();
            const RectF thumb_box = RectF::FromXYWH(tx - 12.0f, ty - 12.0f, 24.0f, 24.0f);
            if (auto* sh_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.42f})) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, thumb_box, sh_br, 18.0f);
            }
            if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.96f})) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, thumb_box, ring_br, 15.5f);
            }
            if (auto* fill_br = ctx.brushes->GetOrCreateSolidBrush(cur_opaque)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, thumb_box, fill_br, 11.0f);
            }
        }

        // 3. Hue Spectrum Bar (cached 7-stop rainbow gradient via FillRectangle GPU quad path)
        {
            const D2D1_RECT_F hue_rc = D2D1::RectF(
                cp.hue_rect.left, cp.hue_rect.top, cp.hue_rect.right, cp.hue_rect.bottom);
            if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(frame_bd)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(hue_rc.left - 1.0f, hue_rc.top - 1.0f, hue_rc.right + 1.0f, hue_rc.bottom + 1.0f),
                    bbr);
            }
            if (!picker_hue_stops_) {
                const D2D1_GRADIENT_STOP hue_stops[7] = {
                    {0.0f / 6.0f, D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f)},
                    {1.0f / 6.0f, D2D1::ColorF(1.0f, 1.0f, 0.0f, 1.0f)},
                    {2.0f / 6.0f, D2D1::ColorF(0.0f, 1.0f, 0.0f, 1.0f)},
                    {3.0f / 6.0f, D2D1::ColorF(0.0f, 1.0f, 1.0f, 1.0f)},
                    {4.0f / 6.0f, D2D1::ColorF(0.0f, 0.0f, 1.0f, 1.0f)},
                    {5.0f / 6.0f, D2D1::ColorF(1.0f, 0.0f, 1.0f, 1.0f)},
                    {6.0f / 6.0f, D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f)},
                };
                ctx.dc->CreateGradientStopCollection(
                    hue_stops, 7, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &picker_hue_stops_);
            }
            if (picker_hue_stops_) {
                Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> hue_br;
                if (SUCCEEDED(ctx.dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(hue_rc.left, hue_rc.top),
                            D2D1::Point2F(hue_rc.right, hue_rc.top)),
                        picker_hue_stops_.Get(),
                        &hue_br))) {
                    ctx.dc->FillRectangle(hue_rc, hue_br.Get());
                }
            }

            // Hue draggable thumb via CircleFill (0xEA3B) glyph atlas (0 curved primitives)
            const float hx = cp.hue_rect.left + std::clamp(picker_h_ / 360.0f, 0.0f, 1.0f) * cp.hue_rect.Width();
            const float hy = cp.hue_rect.Center().y;
            const RectF hbox = RectF::FromXYWH(hx - 12.0f, hy - 12.0f, 24.0f, 24.0f);
            const ColorRgba pure_hue = HsvToRgb(picker_h_, 1.0f, 1.0f);
            if (auto* sh_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.40f})) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, hbox, sh_br, 17.5f);
            }
            if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.96f})) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, hbox, ring_br, 15.0f);
            }
            if (auto* fill_br = ctx.brushes->GetOrCreateSolidBrush(pure_hue)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, hbox, fill_br, 10.5f);
            }
        }

        // 4. Input labels above the 4 child InlineEditBox widgets (HEX | R | G | B)
        if (auto* lbl_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
            auto draw_lbl = [&](const RectF& lrc, std::wstring_view text, DWRITE_TEXT_ALIGNMENT align) {
                if (auto layout = ctx.brushes->CreateTextLayout(
                        text, core::TextFormatRole::Caption, lrc.Width(), lrc.Height(), false)) {
                    layout->SetTextAlignment(align);
                    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(D2D1::Point2F(lrc.left, lrc.top), layout.Get(), lbl_br);
                }
            };
            draw_lbl(cp.hex_label_rc, L"HEX", DWRITE_TEXT_ALIGNMENT_LEADING);
            draw_lbl(cp.r_label_rc, L"R", DWRITE_TEXT_ALIGNMENT_CENTER);
            draw_lbl(cp.g_label_rc, L"G", DWRITE_TEXT_ALIGNMENT_CENTER);
            draw_lbl(cp.b_label_rc, L"B", DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // 5. Compact 8-preset strip via CircleFill (0xEA3B) glyph atlas (0 curved primitives)
        const auto& presets = (owner_->color_picker_target_ == ColorPickerTarget::AccentColor)
            ? GetAccentColorPresets()
            : GetSolidWallpaperPresets();
        for (size_t p = 0; p < presets.size(); ++p) {
            const RectF prc = cp.preset_rects[p];
            const ColorRgba sw = presets[p];
            const bool active = SameRgbBytes(sw, picker_current_color_);
            const bool hov = (hovered_.zone == HitTarget::Zone::ColorPickerPreset &&
                              hovered_.primary_index == p);
            const RectF pbox = RectF::FromXYWH(
                prc.left - 4.0f, prc.top - 4.0f, prc.Width() + 8.0f, prc.Height() + 8.0f);
            const float d_base = prc.Height();

            if (active) {
                const ColorRgba outer_col = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, 0.92f}
                    : ColorRgba{0.10f, 0.10f, 0.10f, 0.88f};
                if (auto* obr = ctx.brushes->GetOrCreateSolidBrush(outer_col)) {
                    ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, obr, d_base + 5.5f);
                }
                if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
                    ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, cbr, d_base + 2.5f);
                }
            } else if (hov) {
                const ColorRgba hov_col = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, 0.45f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, 0.32f};
                if (auto* hbr = ctx.brushes->GetOrCreateSolidBrush(hov_col)) {
                    ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, hbr, d_base + 3.0f);
                }
            }
            if (auto* fbr = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{sw.r, sw.g, sw.b, 1.0f})) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, fbr, d_base);
            }
        }

        // 6. Footer buttons (Cancel / Apply)
        InlineActionBtn cancel_b{};
        cancel_b.label = std::wstring(Tr(StringId::RunDialogCancel));
        PaintInlineButton(
            ctx,
            cancel_b,
            cp.cancel_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalCancelBtn,
            pressed_.zone == HitTarget::Zone::ModalCancelBtn,
            is_dark);

        InlineActionBtn apply_b{};
        apply_b.label = std::wstring(TrZhEn(L"应用", L"Apply"));
        apply_b.icon = core::FluentIconGlyph::CheckMark;
        apply_b.accent = true;
        PaintInlineButton(
            ctx,
            apply_b,
            cp.apply_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
            pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
            is_dark);
    }

    void PaintActiveHoursPickerModal(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const {
        const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(local);
        const ColorRgba card_bg = is_dark
            ? ColorRgba{0.155f, 0.155f, 0.175f, 0.985f}
            : ColorRgba{0.985f, 0.985f, 0.992f, 0.985f};
        const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(
            D2D1::RectF(ahl.card_rc.left, ahl.card_rc.top, ahl.card_rc.right, ahl.card_rc.bottom),
            8.0f,
            8.0f);
        if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
            ctx.dc->FillRoundedRectangle(crr, cbr);
        }

        auto* text_pri = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary);
        auto* text_sec = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary);
        const ColorRgba accent = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);

        // Title
        if (text_pri) {
            if (auto layout = ctx.brushes->CreateTextLayout(
                    TrZhEn(L"活跃时间", L"Active hours"),
                    core::TextFormatRole::Subtitle,
                    ahl.title_rc.Width(),
                    ahl.title_rc.Height(),
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(ahl.title_rc.left, ahl.title_rc.top), layout.Get(), text_pri);
            }
        }

        const std::array<std::wstring_view, 2> col_labels = {
            TrZhEn(L"开始", L"Start"),
            TrZhEn(L"结束", L"End"),
        };
        const std::array<int32_t, 2> col_hours = {ah_start_hour_, ah_end_hour_};
        const std::array<float, 2> col_offsets = {ah_start_drag_offset_dip_, ah_end_drag_offset_dip_};

        const uint32_t dpi = (owner_ != nullptr) ? owner_->GetDpi() : 96u;
        const float inv_scale = 96.0f / static_cast<float>((std::max)(96u, dpi));
        auto snap_px = [dpi, inv_scale](float dip) noexcept -> float {
            return std::round(dip * (static_cast<float>(dpi) / 96.0f)) * inv_scale;
        };

        constexpr float kWheelItemH = 28.0f;
        const ColorRgba pri_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);

        for (int col = 0; col < 2; ++col) {
            // Column header
            if (text_sec) {
                if (auto lbl = ctx.brushes->CreateTextLayout(
                        col_labels[col],
                        core::TextFormatRole::Caption,
                        ahl.col_label_rects[col].Width(),
                        ahl.col_label_rects[col].Height(),
                        true)) {
                    lbl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    lbl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(ahl.col_label_rects[col].left, ahl.col_label_rects[col].top),
                        lbl.Get(),
                        text_sec);
                }
            }

            const RectF& wrc = ahl.wheel_rects[col];
            const bool is_col_hov =
                (hovered_.zone == HitTarget::Zone::ActiveHoursWheel &&
                 hovered_.primary_index == static_cast<size_t>(col)) ||
                (ah_dragging_col_ == col);
            const bool is_col_focus = (ah_focused_col_ == col);

            // Subtle drum surface
            const ColorRgba drum_bg = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, is_col_hov ? 0.055f : 0.036f}
                : ColorRgba{0.0f, 0.0f, 0.0f, is_col_hov ? 0.048f : 0.030f};
            if (auto* dbr = ctx.brushes->GetOrCreateSolidBrush(drum_bg)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(wrc.left, wrc.top, wrc.right, wrc.bottom), 6.0f, 6.0f),
                    dbr);
            }

            // Center selection band
            const float band_top = wrc.Center().y - kWheelItemH * 0.5f;
            const RectF band_rc = RectF::FromXYWH(wrc.left + 6.0f, band_top, wrc.Width() - 12.0f, kWheelItemH);
            ColorRgba band_bg = is_col_focus
                ? accent.WithAlpha(is_dark ? 0.22f : 0.14f)
                : (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.09f} : ColorRgba{0.0f, 0.0f, 0.0f, 0.065f});
            if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(band_bg)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(band_rc.left, band_rc.top, band_rc.right, band_rc.bottom), 5.0f, 5.0f),
                    bbr);
            }

            // Wheel numbers (-3..+3 clipped strictly inside drum)
            ctx.dc->PushAxisAlignedClip(
                D2D1::RectF(snap_px(wrc.left), snap_px(wrc.top), snap_px(wrc.right), snap_px(wrc.bottom)),
                D2D1_ANTIALIAS_MODE_ALIASED);

            const float center_y = wrc.Center().y;
            for (int off = -3; off <= 3; ++off) {
                const int32_t h = (((col_hours[col] + off) % 24) + 24) % 24;
                const float item_center_y = center_y + static_cast<float>(off) * kWheelItemH + col_offsets[col];
                const float dist = std::abs((item_center_y - center_y) / kWheelItemH);
                if (dist >= 2.55f) {
                    continue;
                }
                float alpha = 1.0f;
                if (dist < 0.35f) {
                    alpha = 1.0f;
                } else if (dist < 1.35f) {
                    alpha = 0.56f - (dist - 0.35f) * 0.14f;
                } else {
                    alpha = (std::max)(0.0f, 0.28f * (1.0f - (dist - 1.35f) / 1.2f));
                }
                const bool is_center = (dist < 0.45f);
                const ColorRgba col_fg = pri_col.WithAlpha(alpha);
                if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(col_fg)) {
                    const std::wstring label = std::format(L"{:02d}:00", h);
                    if (auto tlayout = ctx.brushes->CreateTextLayout(
                            label,
                            is_center ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Body,
                            wrc.Width(),
                            kWheelItemH,
                            true)) {
                        tlayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        tlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(wrc.left, item_center_y - kWheelItemH * 0.5f),
                            tlayout.Get(),
                            fg_br);
                    }
                }
            }

            ctx.dc->PopAxisAlignedClip();
        }

        // Center dash separator
        if (text_sec) {
            if (auto dlayout = ctx.brushes->CreateTextLayout(
                    L"–", core::TextFormatRole::Subtitle, ahl.dash_rc.Width(), ahl.dash_rc.Height(), true)) {
                dlayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                dlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(D2D1::Point2F(ahl.dash_rc.left, ahl.dash_rc.top), dlayout.Get(), text_sec);
            }
        }

        // Live duration line
        const int32_t span = GetActiveHoursSpan();
        const bool valid = (span >= 1 && span <= 18);
        std::wstring status_text;
        if (!valid) {
            status_text = std::wstring(TrZhEn(L"时长需为 1–18 小时", L"Must be 1–18 hours"));
        } else {
            const bool overnight = (ah_end_hour_ < ah_start_hour_);
            if (I18n::IsEnglish()) {
                status_text = overnight
                    ? std::format(L"{}h · overnight", span)
                    : std::format(L"{} hours", span);
            } else {
                status_text = overnight
                    ? ZhUiStr(std::format(L"{} 小时 · 跨午夜", span))
                    : ZhUiStr(std::format(L"{} 小时", span));
            }
        }
        auto* status_br = valid
            ? text_sec
            : ctx.brushes->GetBrush(core::ThemeBrushRole::Warning);
        if (status_br) {
            if (auto slayout = ctx.brushes->CreateTextLayout(
                    status_text,
                    core::TextFormatRole::Caption,
                    ahl.status_rc.Width(),
                    ahl.status_rc.Height(),
                    true)) {
                slayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                slayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(D2D1::Point2F(ahl.status_rc.left, ahl.status_rc.top), slayout.Get(), status_br);
            }
        }

        // Footer buttons
        InlineActionBtn cancel_b{};
        cancel_b.label = std::wstring(Tr(StringId::RunDialogCancel));
        PaintInlineButton(
            ctx,
            cancel_b,
            ahl.cancel_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalCancelBtn,
            pressed_.zone == HitTarget::Zone::ModalCancelBtn,
            is_dark);

        InlineActionBtn confirm_b{};
        confirm_b.label = std::wstring(TrZhEn(L"确定", L"Save"));
        confirm_b.icon = core::FluentIconGlyph::CheckMark;
        confirm_b.accent = true;
        confirm_b.enabled = valid;
        PaintInlineButton(
            ctx,
            confirm_b,
            ahl.confirm_btn_rc,
            valid && hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
            valid && pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
            is_dark);
    }

    void PaintModalOverlay(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const {
        // FillRectangle scrim (DWM clips outer window corners; zero extra curve primitive)
        if (auto* scrim = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.46f})) {
            ctx.dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()), scrim);
        }

        if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
            PaintColorPickerModal(ctx, local, is_dark);
            return;
        }
        if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
            PaintActiveHoursPickerModal(ctx, local, is_dark);
            return;
        }

        const RectF card = GetModalCardRect(local);
        const ColorRgba card_bg = is_dark
            ? ColorRgba{0.16f, 0.16f, 0.18f, 0.98f}
            : ColorRgba{0.98f, 0.98f, 0.99f, 0.98f};
        const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(
            D2D1::RectF(card.left, card.top, card.right, card.bottom), 8.0f, 8.0f);
        if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
            ctx.dc->FillRoundedRectangle(crr, cbr);
        }

        std::wstring_view hdr_text;
        if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
            hdr_text = TrZhEn(L"保留这些显示设置吗？", L"Keep these display settings?");
        } else if (owner_->active_modal_ == OverlayModalKind::RestoreDefaultsConfirm) {
            hdr_text = TrZhEn(L"确认恢复默认配置？", L"Restore default settings?");
        } else if (owner_->active_modal_ == OverlayModalKind::UpdateDeployConfirm) {
            hdr_text = TrZhEn(L"确认部署 LiteShell 更新？", L"Deploy LiteShell update?");
        } else if (owner_->active_modal_ == OverlayModalKind::WuUninstallConfirm) {
            hdr_text = TrZhEn(L"确认卸载此 Windows 更新？", L"Uninstall this Windows update?");
        } else if (owner_->active_modal_ == OverlayModalKind::WuRebootConfirm) {
            hdr_text = TrZhEn(L"立即更新并重启电脑？", L"Update and restart now?");
        } else if (owner_->active_modal_ == OverlayModalKind::WuShutdownConfirm) {
            hdr_text = TrZhEn(L"立即更新并关闭电脑？", L"Update and shut down now?");
        } else {
            hdr_text = TrZhEn(L"确认卸载 LiteShell？", L"Uninstall LiteShell?");
        }

        if (auto hlayout = ctx.brushes->CreateTextLayout(
                hdr_text, core::TextFormatRole::Subtitle, card.Width() - 36.0f, 26.0f, true)) {
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(card.left + 18.0f, card.top + 14.0f), hlayout.Get(), fg);
            }
        }

        const RectF inner{card.left + 18.0f, card.top + 44.0f, card.right - 18.0f, card.bottom - 16.0f};
        if (owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
            PaintUninstallCardBody(ctx, inner, is_dark);
        } else if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
            const int32_t sec = (std::max)(1, owner_->resolution_revert_seconds_);
            const std::wstring desc = I18n::IsEnglish()
                ? std::format(
                      L"Display settings have been updated. Click 'Keep changes' if the screen looks right, or they will automatically revert in {} seconds.",
                      sec)
                : ZhUiStr(std::format(
                      L"显示设置已更新。如果画面显示正常请点击“保留更改”，否则将在 {} 秒后自动还原为原设置。",
                      sec));
            PaintSimpleConfirmBody(
                ctx,
                inner,
                desc,
                TrZhEn(L"还原设置", L"Revert"),
                TrZhEn(L"保留更改", L"Keep changes"),
                core::FluentIconGlyph::CheckMark,
                false,
                true,
                is_dark);
        } else if (owner_->active_modal_ == OverlayModalKind::RestoreDefaultsConfirm) {
            const std::wstring_view desc = TrZhEn(
                L"将常规与外观配置重置为初始默认值，同时保留当前壁纸与固定项，是否继续？",
                L"Reset general and appearance settings to defaults while keeping your wallpaper and pinned items?");
            PaintSimpleConfirmBody(
                ctx,
                inner,
                desc,
                Tr(StringId::RunDialogCancel),
                TrZhEn(L"确认恢复", L"Restore"),
                core::FluentIconGlyph::History,
                true,
                false,
                is_dark);
        } else if (owner_->active_modal_ == OverlayModalKind::UpdateDeployConfirm) {
            const std::wstring cur_w = os::FileSystemUtils::Utf8ToWide(
                !owner_->update_snapshot_.current_version.empty()
                    ? owner_->update_snapshot_.current_version
                    : UpdateService::GetCurrentVersionString());
            const std::wstring tgt_w = os::FileSystemUtils::Utf8ToWide(
                owner_->update_snapshot_.latest_version);
            const std::wstring desc = I18n::IsEnglish()
                ? std::format(
                      L"Upgrade LiteShell from v{} to v{}. Deployment will request UAC elevation and briefly restart the shell. Continue?",
                      cur_w,
                      tgt_w)
                : ZhUiStr(std::format(
                      L"将从 v{} 升级到 v{}。部署过程将弹出 UAC 提权确认，并短暂重启桌面外壳，是否继续？",
                      cur_w,
                      tgt_w));
            PaintSimpleConfirmBody(
                ctx,
                inner,
                desc,
                Tr(StringId::RunDialogCancel),
                TrZhEn(L"立即部署", L"Deploy now"),
                core::FluentIconGlyph::CheckMark,
                false,
                true,
                is_dark);
        } else if (owner_->active_modal_ == OverlayModalKind::WuUninstallConfirm) {
            const auto& kb = owner_->wu_pending_uninstall_item_;
            const std::wstring target_lbl = !kb.kb_digits.empty()
                ? std::format(L"KB{} ({})", kb.kb_digits, kb.title)
                : kb.title;
            const std::wstring desc = I18n::IsEnglish()
                ? std::format(
                      L"Uninstall {}? Administrator confirmation is required, and the device will not restart automatically.",
                      target_lbl)
                : ZhUiStr(std::format(
                      L"将卸载 {}，需要管理员权限确认，卸载完成后不会自动重启。",
                      target_lbl));
            PaintSimpleConfirmBody(
                ctx,
                inner,
                desc,
                Tr(StringId::RunDialogCancel),
                TrZhEn(L"确认卸载", L"Uninstall"),
                core::FluentIconGlyph::Delete,
                true,
                false,
                is_dark);
        } else if (owner_->active_modal_ == OverlayModalKind::WuRebootConfirm) {
            const std::wstring_view desc = TrZhEn(
                L"将应用待处理的更新并重启电脑，请先保存当前工作。",
                L"Windows will apply pending updates and restart. Please save your work first.");
            PaintSimpleConfirmBody(
                ctx,
                inner,
                desc,
                Tr(StringId::RunDialogCancel),
                TrZhEn(L"更新并重启", L"Update & restart"),
                core::FluentIconGlyph::Restart,
                false,
                true,
                is_dark);
        } else if (owner_->active_modal_ == OverlayModalKind::WuShutdownConfirm) {
            const std::wstring_view desc = TrZhEn(
                L"将应用待处理的更新并关闭电脑，请先保存当前工作。",
                L"Windows will apply pending updates and shut down. Please save your work first.");
            PaintSimpleConfirmBody(
                ctx,
                inner,
                desc,
                Tr(StringId::RunDialogCancel),
                TrZhEn(L"更新并关机", L"Update & shut down"),
                core::FluentIconGlyph::PowerButton,
                false,
                true,
                is_dark);
        }
    }

    void PaintInlineToast(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const {
        if (owner_ == nullptr ||
            owner_->inline_toast_kind_ == InlineToastKind::None ||
            owner_->inline_toast_message_.empty()) {
            inline_toast_rc_dip_ = {};
            return;
        }

        const float area_left = (owner_->mode_ == DialogMode::FullSettings)
            ? GetSidebarWidthDip()
            : 0.0f;
        const float area_w = (std::max)(120.0f, local.Width() - area_left);

        constexpr float kToastH = 36.0f;
        constexpr float kBottomMargin = 14.0f;
        constexpr float kPadX = 14.0f;
        constexpr float kIconW = 18.0f;
        constexpr float kIconGap = 7.0f;

        const float max_pill_w = (std::max)(140.0f, area_w - 36.0f);
        const float max_text_w = (std::max)(48.0f, max_pill_w - kPadX * 2.0f - kIconW - kIconGap);

        Microsoft::WRL::ComPtr<IDWriteTextLayout> msg_layout = ctx.brushes->CreateTextLayout(
            owner_->inline_toast_message_,
            core::TextFormatRole::Body,
            max_text_w,
            kToastH,
            true);
        float text_w = 0.0f;
        if (msg_layout) {
            msg_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(msg_layout->GetMetrics(&metrics))) {
                text_w = (std::min)(max_text_w, metrics.widthIncludingTrailingWhitespace);
            }
        }

        const float pill_w = std::clamp(
            kPadX * 2.0f + kIconW + kIconGap + std::ceil(text_w),
            120.0f,
            max_pill_w);
        const float pill_x = std::floor(area_left + (area_w - pill_w) * 0.5f);
        const float pill_y = std::floor(local.Height() - kBottomMargin - kToastH);
        const RectF rc = RectF::FromXYWH(pill_x, pill_y, pill_w, kToastH);
        inline_toast_rc_dip_ = rc;

        const float op = ctx.accumulated_opacity;

        // Subtle outer drop shadow for visual separation above scrolling settings cards
        ColorRgba shadow_col = is_dark
            ? ColorRgba{0.0f, 0.0f, 0.0f, 0.32f * op}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.12f * op};
        if (auto* sbr = ctx.brushes->GetOrCreateSolidBrush(shadow_col)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(rc.left - 1.0f, rc.top + 2.0f, rc.right + 1.0f, rc.bottom + 3.0f),
                    9.0f,
                    9.0f),
                sbr);
        }

        // Elevated toast surface pill
        ColorRgba bg_col = is_dark
            ? ColorRgba{0.17f, 0.17f, 0.19f, 0.96f * op}
            : ColorRgba{0.98f, 0.98f, 0.99f, 0.97f * op};
        if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 8.0f, 8.0f),
                bg_br);
        }

        ColorRgba border_col = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.14f * op}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.12f * op};
        if (auto* bd_br = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(rc.left + 0.5f, rc.top + 0.5f, rc.right - 0.5f, rc.bottom - 0.5f),
                    7.5f,
                    7.5f),
                bd_br,
                1.0f);
        }

        const bool is_warn = (owner_->inline_toast_kind_ == InlineToastKind::Warning);
        const core::ThemeBrushRole icon_role =
            is_warn ? core::ThemeBrushRole::Warning : core::ThemeBrushRole::Success;
        const core::FluentIconGlyph icon_glyph =
            is_warn ? core::FluentIconGlyph::Warning : core::FluentIconGlyph::CheckMark;
        ColorRgba icon_col = ctx.brushes->GetBrushColor(icon_role);
        icon_col.a *= op;
        if (auto* icon_br = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
            const RectF icon_rc = RectF::FromXYWH(rc.left + kPadX, rc.top, kIconW, kToastH);
            ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph, icon_rc, icon_br, 15.0f);
        }

        if (msg_layout) {
            ColorRgba fg_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
            fg_col.a *= op;
            if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg_col)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(rc.left + kPadX + kIconW + kIconGap, rc.top),
                    msg_layout.Get(),
                    fg_br);
            }
        }
    }

    SettingsDialogWindow* owner_ = nullptr;
    std::vector<SettingRow> rows_;
    bool rebuilding_rows_ = false;
    float sidebar_width_dip_ = kDefaultSidebarWidthDip;
    float content_height_dip_ = 0.0f;
    float scroll_y_dip_ = 0.0f;
    bool touchpad_gestures_expanded_ = false;
    bool input_profiles_expanded_ = false;
    bool input_advanced_expanded_ = false;
    bool input_pinyin_expanded_ = false;
    bool input_wubi_expanded_ = false;
    bool update_notes_expanded_ = false;

    // In-app Fluent Color Picker modal state
    float picker_h_ = 206.0f;
    float picker_s_ = 1.0f;
    float picker_v_ = 0.83f;
    ColorRgba picker_initial_color_{};
    ColorRgba picker_current_color_{};
    bool dragging_sv_ = false;
    bool dragging_hue_ = false;
    bool syncing_picker_inputs_ = false;
    std::shared_ptr<ui::InlineEditBox> picker_hex_edit_;
    std::shared_ptr<ui::InlineEditBox> picker_r_edit_;
    std::shared_ptr<ui::InlineEditBox> picker_g_edit_;
    std::shared_ptr<ui::InlineEditBox> picker_b_edit_;
    mutable Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> picker_v_stops_;
    mutable Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> picker_hue_stops_;

    // In-app Fluent Active Hours dual scroll-wheel picker modal state
    int32_t ah_start_hour_ = 8;
    int32_t ah_end_hour_ = 23;
    int ah_focused_col_ = 0;
    int ah_dragging_col_ = -1;
    float ah_drag_start_y_ = 0.0f;
    float ah_drag_origin_y_ = 0.0f;
    bool ah_drag_moved_ = false;
    float ah_start_drag_offset_dip_ = 0.0f;
    float ah_end_drag_offset_dip_ = 0.0f;
    float ah_wheel_accum_ = 0.0f;

    HitTarget hovered_{};
    HitTarget pressed_{};
    ui::InlineVerticalScrollbar scrollbar_;
    mutable RectF inline_toast_rc_dip_{};
};

// ============================================================================
// SettingsDialogWindow Implementation
// ============================================================================

SettingsDialogWindow::SettingsDialogWindow() = default;

SettingsDialogWindow::~SettingsDialogWindow() noexcept {
    Shutdown();
}

bool SettingsDialogWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    alive_token_ = std::make_shared<AsyncLifetime>();
    return true;
}

void SettingsDialogWindow::Shutdown() noexcept {
    if (has_pending_resolution_revert_) {
        RevertPendingResolutionChange();
    }

    os::OcrModelManager::Instance().SetProgressCallback({});

    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
        alive_token_.reset();
    }

    ++lifecycle_seq_;
    is_visible_ = false;
    is_opening_ = false;
    is_dragging_window_ = false;
    browse_modal_open_ = false;
    active_modal_ = OverlayModalKind::None;
    inline_toast_kind_ = InlineToastKind::None;
    inline_toast_message_.clear();

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
        ::KillTimer(GetHwnd(), kInlineToastTimerId);
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
        Hide();
    }

    displays_.clear();
    displays_.shrink_to_fit();
    input_catalog_.clear();
    input_catalog_.shrink_to_fit();
    input_catalog_loaded_ = false;
    input_snapshot_ = {};
    recording_gpu_adapters_.clear();
    recording_gpu_adapters_.shrink_to_fit();
    recording_gpus_loaded_ = false;
    recording_gpus_loading_ = false;
    ++recording_gpus_seq_;
    system_power_snapshots_loaded_ = false;
    ReleaseIdleWindowAndWidgets();
}

void SettingsDialogWindow::ShowSettings(
    HMONITOR preferred_monitor,
    std::optional<NavTab> target_tab,
    bool scroll_to_bottom) {
    (void)OpenInternal(DialogMode::FullSettings, preferred_monitor, target_tab, scroll_to_bottom);
}

void SettingsDialogWindow::ShowUninstallConfirm(HMONITOR preferred_monitor) {
    if (is_visible_ && IsValid() && mode_ == DialogMode::FullSettings) {
        if (has_pending_resolution_revert_) {
            RevertPendingResolutionChange();
        }
        keep_user_config_ = false;
        active_modal_ = OverlayModalKind::UninstallConfirm;
        if (root_widget_) {
            root_widget_->SetColorPickerInputsVisible(false);
            root_widget_->Invalidate();
        }
        if (surface_.IsValid()) {
            widget_host_.RenderToSurface();
        }
        (void)ForceActivateWindow(GetHwnd());
        return;
    }

    (void)OpenInternal(DialogMode::StandaloneUninstall, preferred_monitor);
}

void SettingsDialogWindow::ToggleSettings(
    HMONITOR preferred_monitor,
    std::optional<NavTab> target_tab) {
    if (is_visible_ && mode_ == DialogMode::FullSettings &&
        (!target_tab.has_value() || active_tab_ == *target_tab)) {
        HideDialog(true);
    } else {
        ShowSettings(preferred_monitor, target_tab);
    }
}

bool SettingsDialogWindow::OpenInternal(
    DialogMode desired_mode,
    HMONITOR preferred_monitor,
    std::optional<NavTab> target_tab,
    bool scroll_to_bottom) {
    if (browse_modal_open_) {
        if (IsValid()) {
            (void)ForceActivateWindow(GetHwnd());
        }
        return true;
    }

    ++lifecycle_seq_;
    pending_teardown_seq_ = 0;
    is_opening_ = true;
    uninstall_launched_ = false;
    ocr_download_snapshot_ = os::OcrModelManager::Instance().GetSnapshot();
    recording_gpu_adapters_.clear();
    recording_gpus_loaded_ = false;
    recording_gpus_loading_ = false;
    ++recording_gpus_seq_;

    if (target_tab.has_value() && *target_tab == NavTab::Security && !os::IsDefenderAvailable()) {
        target_tab = NavTab::System;
    }

    const bool mode_changed = (mode_ != desired_mode);
    const bool has_target_tab =
        (desired_mode == DialogMode::FullSettings && target_tab.has_value());
    const bool tab_changed = has_target_tab && (active_tab_ != *target_tab);
    if ((mode_changed || tab_changed) && has_pending_resolution_revert_) {
        RevertPendingResolutionChange();
    }
    mode_ = desired_mode;
    if (tab_changed) {
        active_tab_ = *target_tab;
    }
    if (active_tab_ == NavTab::Security && !os::IsDefenderAvailable()) {
        active_tab_ = NavTab::System;
    }
    if (mode_ == DialogMode::StandaloneUninstall) {
        keep_user_config_ = false;
        active_modal_ = OverlayModalKind::None;
        if (root_widget_) {
            root_widget_->SetColorPickerInputsVisible(false);
        }
    } else if (mode_changed || tab_changed ||
               (has_target_tab && active_modal_ != OverlayModalKind::None &&
                active_modal_ != OverlayModalKind::ResolutionRevertConfirm)) {
        active_modal_ = OverlayModalKind::None;
        if (root_widget_) {
            root_widget_->SetColorPickerInputsVisible(false);
        }
    }

    if (mode_changed || !is_visible_) {
        user_dragged_position_ = false;
    }

    active_monitor_ = ResolveTargetMonitor(preferred_monitor);
    uint32_t target_dpi = kDefaultSystemDpi;
    const RectI centered_bounds = ComputeCenteredBounds(active_monitor_, mode_, target_dpi);

    if (!EnsureWindowAndSurface(centered_bounds, target_dpi)) {
        is_opening_ = false;
        return false;
    }

    if (mode_ == DialogMode::FullSettings) {
        if (active_tab_ == NavTab::Display) {
            RefreshDisplaySnapshots();
            RefreshHardwareSnapshots();
        } else if (active_tab_ == NavTab::Security) {
            RefreshDefenderStatusAsync();
        } else if (active_tab_ == NavTab::WindowsUpdate) {
            RefreshWindowsUpdateSnapshotAsync(false);
        } else if (active_tab_ == NavTab::System) {
            RefreshSystemAndPowerSnapshots();
            if (update_service_ != nullptr) {
                update_snapshot_ = update_service_->GetSnapshot();
            }
        }
    }

    if (!user_dragged_position_ || mode_changed) {
        ApplyWindowGeometryForCurrentState();
    }

    if (root_widget_) {
        if (mode_changed || tab_changed) {
            root_widget_->ResetScroll();
        }
        root_widget_->RebuildRows();
        if (scroll_to_bottom) {
            root_widget_->ScrollToBottom();
        }
    }

    const wchar_t* win_title = (mode_ == DialogMode::StandaloneUninstall)
        ? TrZhEnC(L"卸载 LiteShell", L"Uninstall LiteShell")
        : TrZhEnC(L"LiteShell 设置", L"LiteShell Settings");
    ::SetWindowTextW(GetHwnd(), win_title);

    is_visible_ = true;
    Show(::IsIconic(GetHwnd()) ? SW_RESTORE : SW_SHOW);
    SetZOrder(HWND_TOPMOST);
    (void)ForceActivateWindow(GetHwnd());
    ::SetFocus(GetHwnd());

    surface_.Invalidate();
    widget_host_.RenderToSurface();

    is_opening_ = false;

    if (mode_ == DialogMode::FullSettings && !recording_gpus_loaded_ && !recording_gpus_loading_) {
        RefreshRecordingGpusAsync();
    }

    if (visibility_changed_cb_) {
        visibility_changed_cb_(true, active_monitor_);
    }
    return true;
}

void SettingsDialogWindow::HideDialog(bool notify_bus) {
    if (!is_visible_ && !IsValid()) {
        return;
    }

    if (has_pending_resolution_revert_) {
        RevertPendingResolutionChange();
    }

    if (is_dragging_window_) {
        is_dragging_window_ = false;
        if (::GetCapture() == GetHwnd()) {
            ::ReleaseCapture();
        }
    }

    is_visible_ = false;
    is_opening_ = false;
    active_modal_ = OverlayModalKind::None;
    inline_toast_kind_ = InlineToastKind::None;
    inline_toast_message_.clear();
    user_dragged_position_ = false;
    wu_policy_draft_dirty_ = false;
    if (root_widget_) {
        root_widget_->SetColorPickerInputsVisible(false);
    }

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
        ::KillTimer(GetHwnd(), kInlineToastTimerId);
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
        Hide();
    }

    TrimResources();

    if (notify_bus && visibility_changed_cb_) {
        visibility_changed_cb_(false, active_monitor_);
    }
}

bool SettingsDialogWindow::EnsureWindowAndSurface(
    const RectI& initial_bounds_px,
    uint32_t initial_dpi) {
    if (IsValid() && surface_.IsValid() && root_widget_ != nullptr) {
        return true;
    }

    const uint32_t fallback_dpi = (initial_dpi > 0) ? initial_dpi : kDefaultSystemDpi;

    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kSettingsDialogWindowClass;
        params.window_name = TrZhEnC(L"LiteShell 设置", L"LiteShell Settings");
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOPMOST | WS_EX_APPWINDOW;
        params.bounds = !initial_bounds_px.IsEmpty()
                            ? initial_bounds_px
                            : RectI::FromXYWH(
                                  0,
                                  0,
                                  DipToPhysical(kSettingsWidthDip, fallback_dpi),
                                  DipToPhysical(kSettingsHeightDip, fallback_dpi));

        if (!Create(params)) {
            return false;
        }
        (void)SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (!surface_.IsValid()) {
        const SizeI client_px = GetClientSizePx();
        const uint32_t surf_dpi = (initial_dpi > 0) ? initial_dpi : GetDpi();
        if (!surface_.Initialize(
                ctx_.renderEngine,
                GetHwnd(),
                (std::max)(1, client_px.width),
                (std::max)(1, client_px.height),
                surf_dpi)) {
            Destroy();
            return false;
        }
    }

    widget_host_.BindWindowAndSurface(
        GetHwnd(),
        &surface_,
        ctx_.renderEngine,
        ctx_.brushFontCache,
        ctx_.texturePool);
    widget_host_.SetDpi(surface_.GetDpi());
    widget_host_.SetInvalidateCallback([this](const RectF&) {
        if (IsValid() && is_visible_) {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    });

    if (!root_widget_) {
        root_widget_ = std::make_shared<SettingsRootWidget>(this);
        widget_host_.SetRootWidget(root_widget_);
        widget_host_.UpdateLayout(surface_.GetSizeDip());
    }

    RefreshThemeAndMaterial();
    return true;
}

void SettingsDialogWindow::ReleaseIdleWindowAndWidgets() noexcept {
    if (is_visible_ || is_opening_ || browse_modal_open_ || is_dragging_window_ || in_paint_) {
        return;
    }

    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.SetFocusedWidget(nullptr);
    widget_host_.SetRootWidget(nullptr);
    if (root_widget_) {
        root_widget_->ClearAllRows();
        root_widget_.reset();
    }
    widget_host_.SetInvalidateCallback(nullptr);
    widget_host_.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr, nullptr);

    displays_.clear();
    displays_.shrink_to_fit();
    input_catalog_.clear();
    input_catalog_.shrink_to_fit();
    input_catalog_loaded_ = false;
    input_snapshot_ = {};
    recording_gpu_adapters_.clear();
    recording_gpu_adapters_.shrink_to_fit();
    recording_gpus_loaded_ = false;
    recording_gpus_loading_ = false;
    ++recording_gpus_seq_;
    system_power_snapshots_loaded_ = false;

    surface_.Shutdown();
    Destroy();
    backdrop_active_ = false;

    if (used_shell_file_dialog_) {
        used_shell_file_dialog_ = false;
        winrt::clear_factory_cache();
        ::CoFreeUnusedLibrariesEx(0, 0);
    }

    if (ctx_.renderEngine != nullptr) {
        ctx_.renderEngine->TrimDxgiDevice();
    }
}

void SettingsDialogWindow::ScheduleIdleTeardown() noexcept {
    if ((!IsValid() && root_widget_ == nullptr && !surface_.IsValid()) ||
        ctx_.eventBus == nullptr || !alive_token_) {
        return;
    }
    if (lifecycle_seq_ == 0) {
        ++lifecycle_seq_;
    }
    if (pending_teardown_seq_ != lifecycle_seq_) {
        const uint64_t expected_seq = lifecycle_seq_;
        pending_teardown_seq_ = expected_seq;
        ctx_.eventBus->PostCallbackToMainThread(
            [this, alive = alive_token_, expected_seq]() noexcept {
                if (alive && alive->alive.load(std::memory_order_acquire) &&
                    expected_seq == lifecycle_seq_) {
                    ReleaseIdleWindowAndWidgets();
                }
            });
    }
}

void SettingsDialogWindow::TrimResources() {
    if (is_visible_ || is_opening_ || browse_modal_open_) {
        return;
    }

    widget_host_.SuspendAnimationTimer();
    displays_.clear();
    displays_.shrink_to_fit();
    input_catalog_.clear();
    input_catalog_.shrink_to_fit();
    input_catalog_loaded_ = false;
    input_snapshot_ = {};
    recording_gpu_adapters_.clear();
    recording_gpu_adapters_.shrink_to_fit();
    recording_gpus_loaded_ = false;
    recording_gpus_loading_ = false;
    ++recording_gpus_seq_;
    system_power_snapshots_loaded_ = false;
    if (root_widget_) {
        root_widget_->ClearAllRows();
    }
    if (!in_paint_) {
        surface_.SuspendSurfaceResources();
        if (ctx_.renderEngine != nullptr) {
            ctx_.renderEngine->TrimDxgiDevice();
        }
    }
    ScheduleIdleTeardown();
}

void SettingsDialogWindow::OnConfigReloaded(ConfigReloadDomain /*domain_mask*/) {
    if (!is_visible_ || !IsValid()) {
        return;
    }
    const wchar_t* win_title = (mode_ == DialogMode::StandaloneUninstall)
        ? TrZhEnC(L"卸载 LiteShell", L"Uninstall LiteShell")
        : TrZhEnC(L"LiteShell 设置", L"LiteShell Settings");
    wchar_t cur_title[128]{};
    ::GetWindowTextW(GetHwnd(), cur_title, static_cast<int>(std::size(cur_title)));
    if (std::wstring_view(cur_title) != std::wstring_view(win_title)) {
        ::SetWindowTextW(GetHwnd(), win_title);
    }

    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::RefreshThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    if (ctx_.themeManager != nullptr) {
        const auto theme = ctx_.themeManager->GetResolvedTheme();
        corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
        backdrop_active_ =
            ctx_.themeManager->ApplyWindowMaterial(GetHwnd(), core::ShellSurfaceKind::Flyout, true);
    } else {
        (void)SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (is_visible_ && root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::OnDeviceLostRecovered() {
    if (!surface_.IsValid()) {
        return;
    }
    surface_.RecreateSurfaceResources();
    widget_host_.UpdateLayout(surface_.GetSizeDip());
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    surface_.Invalidate();
    if (is_visible_) {
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::OnDisplayTopologyChanged() {
    recording_gpus_loaded_ = false;
    recording_gpus_loading_ = false;
    ++recording_gpus_seq_;
    if (!is_visible_ || !IsValid()) {
        return;
    }
    if (mode_ == DialogMode::FullSettings && active_tab_ == NavTab::Display) {
        RefreshDisplaySnapshots();
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    } else if (mode_ == DialogMode::FullSettings && active_tab_ == NavTab::Launcher) {
        RefreshRecordingGpusAsync();
    }
    RepositionOnActiveMonitor();
}

HMONITOR SettingsDialogWindow::ResolveTargetMonitor(HMONITOR preferred_monitor) const noexcept {
    if (preferred_monitor != nullptr) {
        MONITORINFO mi{sizeof(mi)};
        if (::GetMonitorInfoW(preferred_monitor, &mi) != FALSE) {
            return preferred_monitor;
        }
    }
    POINT pt{0, 0};
    ::GetCursorPos(&pt);
    return ::MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
}

RectI SettingsDialogWindow::ComputeCenteredBounds(
    HMONITOR target_monitor,
    DialogMode mode,
    uint32_t& out_dpi) const noexcept {
    RectI work_rect{};
    out_dpi = GetDpiForMonitorSafe(target_monitor);

    if (ctx_.workAreaMgr != nullptr && target_monitor != nullptr) {
        if (const auto* mon = ctx_.workAreaMgr->FindMonitor(target_monitor)) {
            work_rect = mon->work_area_rect;
            out_dpi = mon->dpi;
        }
    }
    if (work_rect.IsEmpty() && target_monitor != nullptr) {
        MONITORINFO mi{sizeof(mi)};
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            work_rect = FromWin32Rect(mi.rcWork);
        }
    }
    if (work_rect.IsEmpty()) {
        work_rect = RectI{0, 0, 1920, 1080};
    }

    const int32_t margin_px = DipToPhysical(kWorkAreaMarginDip, out_dpi);
    const int32_t avail_w = (std::max)(320, work_rect.Width() - margin_px * 2);
    const int32_t avail_h = (std::max)(220, work_rect.Height() - margin_px * 2);

    const float nom_w_dip =
        (mode == DialogMode::StandaloneUninstall) ? kUninstallWidthDip : kSettingsWidthDip;
    const float nom_h_dip =
        (mode == DialogMode::StandaloneUninstall) ? kUninstallHeightDip : kSettingsHeightDip;

    const int32_t w_px = (std::min)(DipToPhysical(nom_w_dip, out_dpi), avail_w);
    const int32_t h_px = (std::min)(DipToPhysical(nom_h_dip, out_dpi), avail_h);

    const int32_t x_px = work_rect.left + (work_rect.Width() - w_px) / 2;
    const int32_t y_px = work_rect.top + (work_rect.Height() - h_px) / 2;
    return RectI::FromXYWH(x_px, y_px, w_px, h_px);
}

void SettingsDialogWindow::ApplyWindowGeometryForCurrentState() {
    if (!IsValid()) {
        return;
    }
    uint32_t dpi = GetDpi();
    const RectI bounds = ComputeCenteredBounds(active_monitor_, mode_, dpi);
    const bool bounds_changed =
        (bounds.left != target_bounds_px_.left || bounds.top != target_bounds_px_.top ||
         bounds.right != target_bounds_px_.right || bounds.bottom != target_bounds_px_.bottom);
    if (!bounds_changed && surface_.IsValid() && surface_.GetDpi() == dpi) {
        return;
    }
    target_bounds_px_ = bounds;
    SetBounds(bounds, SWP_NOACTIVATE | SWP_NOZORDER);
    surface_.Resize(bounds.Width(), bounds.Height(), dpi);
    widget_host_.SetDpi(dpi);
    widget_host_.UpdateLayout(surface_.GetSizeDip());
}

void SettingsDialogWindow::RepositionOnActiveMonitor() {
    if (!is_visible_ || !IsValid() || is_dragging_window_) {
        return;
    }
    active_monitor_ = ResolveTargetMonitor(active_monitor_);
    if (!user_dragged_position_) {
        ApplyWindowGeometryForCurrentState();
    }
    if (surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    os::Win32Window::OnDpiChanged(new_dpi, suggested_rect);
    target_bounds_px_ = suggested_rect;
    if (surface_.IsValid()) {
        surface_.Resize(
            (std::max)(1, suggested_rect.Width()),
            (std::max)(1, suggested_rect.Height()),
            new_dpi);
        widget_host_.SetDpi(new_dpi);
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
        surface_.Invalidate();
        if (is_visible_) {
            widget_host_.RenderToSurface();
        }
    }
}

void SettingsDialogWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_visible_ && surface_.IsValid() &&
        !(root_widget_ && root_widget_->IsRebuildingRows())) {
        ScopedFlagGuard paint_guard(in_paint_);
        widget_host_.RenderToSurface();
    }
    ::EndPaint(GetHwnd(), &ps);
}

std::optional<LRESULT> SettingsDialogWindow::HandleMessage(
    UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_ERASEBKGND) {
        return 1;
    }

    if (msg == WM_DISPLAYCHANGE) {
        OnDisplayTopologyChanged();
        return 0;
    }

    if (msg == WM_POWERBROADCAST &&
        (wparam == PBT_APMPOWERSTATUSCHANGE || wparam == PBT_POWERSETTINGCHANGE)) {
        if (is_visible_ && mode_ == DialogMode::FullSettings && active_tab_ == NavTab::System) {
            RefreshSystemAndPowerSnapshots();
            if (root_widget_) {
                root_widget_->RebuildRows();
            }
        }
        return TRUE;
    }

    if (msg == WM_TIMER && wparam == kInlineToastTimerId) {
        DismissInlineToast();
        return 0;
    }

    if (msg == WM_TIMER && wparam == kResolutionRevertTimerId) {
        if (active_modal_ == OverlayModalKind::ResolutionRevertConfirm &&
            has_pending_resolution_revert_) {
            --resolution_revert_seconds_;
            if (resolution_revert_seconds_ <= 0) {
                RevertPendingResolutionChange();
            } else {
                if (root_widget_) {
                    root_widget_->Invalidate();
                }
                if (is_visible_ && surface_.IsValid()) {
                    ScopedFlagGuard paint_guard(in_paint_);
                    widget_host_.RenderToSurface();
                }
            }
        } else if (IsValid()) {
            ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
        }
        return 0;
    }

    if (msg == WM_CLOSE) {
        RequestCloseWithUnsavedCheck();
        return 0;
    }

    // Header bar drag support
    if (msg == WM_LBUTTONDOWN && root_widget_ != nullptr) {
        const PointF pt_dip{
            PhysicalToDip(GET_X_LPARAM(lparam), GetDpi()),
            PhysicalToDip(GET_Y_LPARAM(lparam), GetDpi()),
        };
        if (active_modal_ == OverlayModalKind::None && root_widget_->IsHeaderDragPoint(pt_dip)) {
            is_dragging_window_ = true;
            ::GetCursorPos(&drag_start_cursor_screen_);
            drag_start_window_bounds_ = GetWindowBounds();
            ::SetCapture(GetHwnd());
            return 0;
        }
    } else if (msg == WM_MOUSEMOVE && is_dragging_window_) {
        POINT cur_pt{};
        if (::GetCursorPos(&cur_pt) != FALSE) {
            const int32_t dx = cur_pt.x - drag_start_cursor_screen_.x;
            const int32_t dy = cur_pt.y - drag_start_cursor_screen_.y;
            if (std::abs(dx) > 1 || std::abs(dy) > 1) {
                user_dragged_position_ = true;
            }
            const RectI moved = drag_start_window_bounds_.Offset(dx, dy);
            target_bounds_px_ = moved;
            SetBounds(
                moved,
                SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            active_monitor_ = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST);
        }
        return 0;
    } else if (msg == WM_LBUTTONUP && is_dragging_window_) {
        is_dragging_window_ = false;
        if (::GetCapture() == GetHwnd()) {
            ::ReleaseCapture();
        }
        return 0;
    } else if (msg == WM_CAPTURECHANGED && is_dragging_window_) {
        is_dragging_window_ = false;
    }

    if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        ui_res.has_value()) {
        // Defer redraws to WM_PAINT (triggered via InvalidateRect in invalidate_callback_) so high-frequency
        // wheel/touch-pan/mousemove bursts coalesce naturally instead of double-presenting per input message.
        return ui_res;
    }

    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

// ============================================================================
// Display Mode Enumeration & Switching (Pure Win32 Display APIs)
// ============================================================================

void SettingsDialogWindow::RefreshDisplaySnapshots() {
    displays_.clear();

    // Query friendly monitor names via QueryDisplayConfig
    struct PathFriendlyInfo {
        std::wstring friendly_name;
        bool is_internal = false;
    };
    std::unordered_map<std::wstring, PathFriendlyInfo> gdi_to_friendly;

    UINT32 path_count = 0;
    UINT32 mode_count = 0;
    if (::GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) == ERROR_SUCCESS &&
        path_count > 0) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
        if (::QueryDisplayConfig(
                QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) ==
            ERROR_SUCCESS) {
            paths.resize(path_count);
            for (const auto& p : paths) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
                src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                src_name.header.size = sizeof(src_name);
                src_name.header.adapterId = p.sourceInfo.adapterId;
                src_name.header.id = p.sourceInfo.id;
                if (::DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) {
                    continue;
                }

                DISPLAYCONFIG_TARGET_DEVICE_NAME tgt_name{};
                tgt_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                tgt_name.header.size = sizeof(tgt_name);
                tgt_name.header.adapterId = p.targetInfo.adapterId;
                tgt_name.header.id = p.targetInfo.id;

                PathFriendlyInfo info{};
                info.is_internal =
                    (p.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL) ||
                    (p.targetInfo.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED);
                if (::DisplayConfigGetDeviceInfo(&tgt_name.header) == ERROR_SUCCESS &&
                    tgt_name.monitorFriendlyDeviceName[0] != L'\0') {
                    info.friendly_name = tgt_name.monitorFriendlyDeviceName;
                }
                gdi_to_friendly[src_name.viewGdiDeviceName] = std::move(info);
            }
        }
    }

    for (DWORD dev_idx = 0;; ++dev_idx) {
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        if (::EnumDisplayDevicesW(nullptr, dev_idx, &dd, 0) == FALSE) {
            break;
        }
        if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
            continue;
        }

        DEVMODEW cur_dm{};
        cur_dm.dmSize = sizeof(cur_dm);
        if (::EnumDisplaySettingsExW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur_dm, 0) == FALSE) {
            continue;
        }

        DisplayAdapterSnapshot snap{};
        snap.device_name = dd.DeviceName;
        snap.is_primary = ((dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0);
        snap.current_width = cur_dm.dmPelsWidth;
        snap.current_height = cur_dm.dmPelsHeight;
        snap.current_hz = (cur_dm.dmDisplayFrequency > 1) ? cur_dm.dmDisplayFrequency : 60;

        const size_t disp_num = displays_.size() + 1;
        auto fit = gdi_to_friendly.find(snap.device_name);
        if (fit != gdi_to_friendly.end() && !fit->second.friendly_name.empty()) {
            snap.friendly_name = std::format(L"{}: {}", disp_num, fit->second.friendly_name);
        } else if (fit != gdi_to_friendly.end() && fit->second.is_internal) {
            snap.friendly_name = std::format(
                L"{}: {}", disp_num, TrZhEn(L"内建显示器", L"Internal Display"));
        } else {
            snap.friendly_name = std::format(
                L"{}: {}", disp_num, TrZhEn(L"外接显示器", L"External Display"));
        }

        const bool cur_landscape = (cur_dm.dmPelsWidth >= cur_dm.dmPelsHeight);
        for (DWORD m_idx = 0;; ++m_idx) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (::EnumDisplaySettingsExW(dd.DeviceName, m_idx, &dm, 0) == FALSE) {
                break;
            }
            if (dm.dmBitsPerPel < 24 || dm.dmPelsWidth < 800 || dm.dmPelsHeight < 600) {
                continue;
            }
            const bool mode_landscape = (dm.dmPelsWidth >= dm.dmPelsHeight);
            if (mode_landscape != cur_landscape) {
                continue;
            }

            DisplayResolutionOption res_opt{dm.dmPelsWidth, dm.dmPelsHeight};
            if (std::find(
                    snap.supported_resolutions.begin(),
                    snap.supported_resolutions.end(),
                    res_opt) == snap.supported_resolutions.end()) {
                snap.supported_resolutions.push_back(res_opt);
            }

            if (dm.dmPelsWidth == snap.current_width &&
                dm.dmPelsHeight == snap.current_height &&
                dm.dmDisplayFrequency > 1) {
                if (std::find(
                        snap.supported_hz.begin(),
                        snap.supported_hz.end(),
                        dm.dmDisplayFrequency) == snap.supported_hz.end()) {
                    snap.supported_hz.push_back(dm.dmDisplayFrequency);
                }
            }
        }

        if (std::find(snap.supported_hz.begin(), snap.supported_hz.end(), snap.current_hz) ==
            snap.supported_hz.end()) {
            snap.supported_hz.push_back(snap.current_hz);
        }
        std::sort(snap.supported_hz.begin(), snap.supported_hz.end(), std::greater<uint32_t>());

        const DisplayResolutionOption cur_res{snap.current_width, snap.current_height};
        if (std::find(
                snap.supported_resolutions.begin(),
                snap.supported_resolutions.end(),
                cur_res) == snap.supported_resolutions.end()) {
            snap.supported_resolutions.push_back(cur_res);
        }
        std::sort(
            snap.supported_resolutions.begin(),
            snap.supported_resolutions.end(),
            [](const DisplayResolutionOption& a, const DisplayResolutionOption& b) noexcept {
                const uint64_t area_a = static_cast<uint64_t>(a.width) * a.height;
                const uint64_t area_b = static_cast<uint64_t>(b.width) * b.height;
                if (area_a != area_b) {
                    return area_a > area_b;
                }
                return a.width > b.width;
            });

        snap.adv = os::QueryDisplayAdvancedInfo(snap.device_name);
        displays_.push_back(std::move(snap));
    }

    if (selected_display_index_ >= displays_.size()) {
        selected_display_index_ = 0;
        for (size_t i = 0; i < displays_.size(); ++i) {
            if (displays_[i].is_primary) {
                selected_display_index_ = i;
                break;
            }
        }
    }
}

void SettingsDialogWindow::RefreshHardwareSnapshots() {
    touchpad_snapshot_ = os::QueryTouchpadSettings();
    hardware_loaded_ = true;
    RefreshPrintersAsync();
}

void SettingsDialogWindow::RefreshPrintersAsync() {
    printers_loading_ = true;
    const uint64_t req_seq = ++printers_query_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            os::PrintersSnapshot snap = os::QueryPrintersSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != printers_query_seq_) {
                        return;
                    }
                    printers_snapshot_ = std::move(snap);
                    printers_loading_ = false;
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Display && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        printers_snapshot_ = os::QueryPrintersSnapshot();
        printers_loading_ = false;
    }
}

void SettingsDialogWindow::RefreshSystemAndPowerSnapshots() {
    power_snapshot_ = os::QueryPowerSettings();
    input_snapshot_ = os::QueryInputSettingsSnapshot();
    system_power_snapshots_loaded_ = true;
}

void SettingsDialogWindow::RefreshInputSnapshot() {
    input_snapshot_ = os::QueryInputSettingsSnapshot();
    if (is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::System && root_widget_) {
        root_widget_->RebuildRows();
    }
}

const std::vector<os::InputLanguageCatalogGroup>& SettingsDialogWindow::EnsureInputCatalogLoaded() {
    if (!input_catalog_loaded_) {
        input_catalog_ = os::QueryAvailableInputCatalog();
        input_catalog_loaded_ = true;
    }
    return input_catalog_;
}

void SettingsDialogWindow::ApplyColorPickerResult(ColorPickerTarget target, ColorRgba chosen) {
    if (ctx_.configCenter == nullptr) {
        return;
    }
    const ColorRgba opaque{
        std::clamp(chosen.r, 0.0f, 1.0f),
        std::clamp(chosen.g, 0.0f, 1.0f),
        std::clamp(chosen.b, 0.0f, 1.0f),
        1.0f};
    auto updated = ctx_.configCenter->GetThemeConfig();
    if (target == ColorPickerTarget::AccentColor) {
        (void)core::ThemeManager::ApplySystemAccentColor(opaque);
        updated.mode.use_system_accent = true;
        updated.mode.custom_accent_color = opaque;
        updated.mode.custom_accent_color_hex = FormatColorHex(opaque);
    } else {
        if (updated.wallpaper.wallpaper_landscape.empty()) {
            const std::wstring sys_wp = core::ThemeManager::QuerySystemDesktopWallpaperPath();
            if (!sys_wp.empty()) {
                updated.wallpaper.wallpaper_landscape = sys_wp;
            }
        }
        updated.wallpaper.mode = "solid";
        updated.wallpaper.fallback_solid_color = opaque;
        updated.wallpaper.fallback_solid_color_hex = FormatColorHex(opaque);
        (void)core::ThemeManager::ApplySystemSolidColorWallpaper(opaque);
    }
    (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(true);
    }
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

bool SettingsDialogWindow::ApplySelectedDisplayRefreshRate(uint32_t new_hz) {
    if (selected_display_index_ >= displays_.size()) {
        return false;
    }
    const std::wstring dev_name = displays_[selected_display_index_].device_name;
    const bool was_drr_enabled = displays_[selected_display_index_].adv.drr_enabled;
    if (was_drr_enabled) {
        (void)os::SetDisplayDrrEnabled(dev_name, false);
    }

    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (::EnumDisplaySettingsExW(dev_name.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) == FALSE) {
        RefreshDisplaySnapshots();
        return false;
    }
    if (dm.dmDisplayFrequency == new_hz) {
        if (was_drr_enabled) {
            RefreshDisplaySnapshots();
        }
        return true;
    }

    dm.dmDisplayFrequency = new_hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY |
                  DM_DISPLAYORIENTATION;

    LONG status = ::ChangeDisplaySettingsExW(dev_name.c_str(), &dm, nullptr, CDS_TEST, nullptr);
    if (status == DISP_CHANGE_SUCCESSFUL) {
        status = ::ChangeDisplaySettingsExW(
            dev_name.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    } else {
        DEVMODEW freq_only{};
        freq_only.dmSize = sizeof(freq_only);
        freq_only.dmDisplayFrequency = new_hz;
        freq_only.dmFields = DM_DISPLAYFREQUENCY;
        status = ::ChangeDisplaySettingsExW(
            dev_name.c_str(), &freq_only, nullptr, CDS_UPDATEREGISTRY, nullptr);
    }

    RefreshDisplaySnapshots();
    if (status != DISP_CHANGE_SUCCESSFUL) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"当前显示驱动不支持切换到该刷新率",
            L"The display driver rejected the requested refresh rate")));
        return false;
    }
    return true;
}

void SettingsDialogWindow::ArmDisplayRevertConfirmation(
    std::wstring dev_name,
    const DEVMODEW& prev_dm) {
    revert_display_device_ = std::move(dev_name);
    revert_display_devmode_ = prev_dm;
    has_pending_resolution_revert_ = true;
    resolution_revert_seconds_ = kResolutionRevertTimeoutSeconds;
    active_modal_ = OverlayModalKind::ResolutionRevertConfirm;
    if (root_widget_) {
        root_widget_->SetColorPickerInputsVisible(false);
    }

    user_dragged_position_ = false;
    if (IsValid()) {
        active_monitor_ = ResolveTargetMonitor(active_monitor_);
        ApplyWindowGeometryForCurrentState();
        (void)::SetTimer(GetHwnd(), kResolutionRevertTimerId, 1000, nullptr);
        (void)ForceActivateWindow(GetHwnd());
        ::SetFocus(GetHwnd());
    }
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid() && !in_paint_) {
        ScopedFlagGuard paint_guard(in_paint_);
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

bool SettingsDialogWindow::ApplySelectedDisplayOrientation(uint32_t new_orientation) {
    if (selected_display_index_ >= displays_.size()) {
        return false;
    }
    const auto& disp = displays_[selected_display_index_];
    if (disp.adv.orientation == new_orientation) {
        return true;
    }
    const std::wstring dev_name = disp.device_name;
    DEVMODEW prev_dm{};
    const bool ok = os::SetDisplayOrientation(dev_name, new_orientation, &prev_dm);
    RefreshDisplaySnapshots();
    if (!ok) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"显示方向切换失败",
            L"Failed to apply the selected display orientation")));
        return false;
    }

    ArmDisplayRevertConfirmation(dev_name, prev_dm);
    return true;
}

bool SettingsDialogWindow::ApplySelectedDisplayResolution(uint32_t width, uint32_t height) {
    if (selected_display_index_ >= displays_.size()) {
        return false;
    }
    const auto& disp = displays_[selected_display_index_];
    if (disp.current_width == width && disp.current_height == height) {
        return true;
    }
    const std::wstring dev_name = disp.device_name;
    const uint32_t preferred_hz = disp.current_hz;

    DEVMODEW prev_dm{};
    prev_dm.dmSize = sizeof(prev_dm);
    if (::EnumDisplaySettingsExW(dev_name.c_str(), ENUM_CURRENT_SETTINGS, &prev_dm, 0) == FALSE) {
        return false;
    }

    DEVMODEW best_dm{};
    bool found_mode = false;
    for (DWORD m_idx = 0;; ++m_idx) {
        DEVMODEW cand{};
        cand.dmSize = sizeof(cand);
        if (::EnumDisplaySettingsExW(dev_name.c_str(), m_idx, &cand, 0) == FALSE) {
            break;
        }
        if (cand.dmPelsWidth == width && cand.dmPelsHeight == height && cand.dmBitsPerPel >= 24) {
            if (!found_mode || cand.dmDisplayFrequency == preferred_hz ||
                (best_dm.dmDisplayFrequency != preferred_hz &&
                 cand.dmDisplayFrequency > best_dm.dmDisplayFrequency)) {
                best_dm = cand;
                found_mode = true;
            }
        }
    }

    if (!found_mode) {
        best_dm = prev_dm;
        best_dm.dmPelsWidth = width;
        best_dm.dmPelsHeight = height;
    }

    best_dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    LONG status = ::ChangeDisplaySettingsExW(dev_name.c_str(), &best_dm, nullptr, CDS_TEST, nullptr);
    if (status == DISP_CHANGE_SUCCESSFUL) {
        status = ::ChangeDisplaySettingsExW(
            dev_name.c_str(), &best_dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
    }

    RefreshDisplaySnapshots();
    if (status != DISP_CHANGE_SUCCESSFUL) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"显示器分辨率切换失败",
            L"Failed to apply the selected display resolution")));
        return false;
    }

    // Arm 15-second Windows-style revert confirmation overlay & recenter window on screen
    ArmDisplayRevertConfirmation(dev_name, prev_dm);
    return true;
}

void SettingsDialogWindow::ConfirmPendingResolutionChange() {
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
    }
    has_pending_resolution_revert_ = false;
    revert_display_device_.clear();
    if (active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
        active_modal_ = OverlayModalKind::None;
    }
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_visible_ && surface_.IsValid() && !in_paint_) {
        ScopedFlagGuard paint_guard(in_paint_);
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::RevertPendingResolutionChange() {
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
    }
    if (has_pending_resolution_revert_ && !revert_display_device_.empty()) {
        has_pending_resolution_revert_ = false;
        DEVMODEW restore_dm = revert_display_devmode_;
        restore_dm.dmSize = sizeof(restore_dm);
        restore_dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                              DM_DISPLAYFREQUENCY | DM_DISPLAYORIENTATION;
        LONG st = ::ChangeDisplaySettingsExW(
            revert_display_device_.c_str(), &restore_dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        if (st != DISP_CHANGE_SUCCESSFUL) {
            restore_dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
            (void)::ChangeDisplaySettingsExW(
                revert_display_device_.c_str(), &restore_dm, nullptr, CDS_UPDATEREGISTRY, nullptr);
        }
        revert_display_device_.clear();
        RefreshDisplaySnapshots();
    } else {
        has_pending_resolution_revert_ = false;
    }

    if (active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
        active_modal_ = OverlayModalKind::None;
    }

    if (is_visible_ && IsValid()) {
        user_dragged_position_ = false;
        active_monitor_ = ResolveTargetMonitor(active_monitor_);
        ApplyWindowGeometryForCurrentState();
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
        if (surface_.IsValid() && !in_paint_) {
            ScopedFlagGuard paint_guard(in_paint_);
            surface_.Invalidate();
            widget_host_.RenderToSurface();
        }
    }
}

// ============================================================================
// System Personalize Registry Sync & Shell Maintenance Actions
// ============================================================================

bool SettingsDialogWindow::QuerySystemAppsDarkMode() noexcept {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            kPersonalizeRegSubKey,
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &val,
            &cb) == ERROR_SUCCESS) {
        return val == 0;
    }
    return core::ThemeManager::QuerySystemDarkMode();
}

bool SettingsDialogWindow::SetSystemAppsAndShellDarkMode(bool dark_mode) noexcept {
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kPersonalizeRegSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hkey,
            nullptr) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return false;
    }

    const DWORD light_val = dark_mode ? 0u : 1u;
    (void)::RegSetValueExW(
        hkey,
        L"AppsUseLightTheme",
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&light_val),
        sizeof(light_val));
    (void)::RegSetValueExW(
        hkey,
        L"SystemUsesLightTheme",
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&light_val),
        sizeof(light_val));
    ::RegCloseKey(hkey);

    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    return true;
}

bool SettingsDialogWindow::SetSystemTransparencyEnabled(bool enabled) noexcept {
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kPersonalizeRegSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &hkey,
            nullptr) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return false;
    }

    const DWORD trans_val = enabled ? 1u : 0u;
    (void)::RegSetValueExW(
        hkey,
        L"EnableTransparency",
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&trans_val),
        sizeof(trans_val));
    ::RegCloseKey(hkey);

    (void)core::ThemeManager::PublishSystemTransparencyPolicy(enabled);
    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));
    return true;
}

void SettingsDialogWindow::SetSystemDesktopWallpaper(std::wstring_view wallpaper_path) noexcept {
    const std::wstring path_str(wallpaper_path);
    // Update both live win32k desktop wallpaper state and HKCU\Control Panel\Desktop\Wallpaper
    // without SPIF_SENDWININICHANGE (avoids synchronous SendMessageTimeout stalls on hung 3rd-party windows).
    (void)::SystemParametersInfoW(
        SPI_SETDESKWALLPAPER,
        0,
        const_cast<wchar_t*>(path_str.c_str()),
        SPIF_UPDATEINIFILE);
}

void SettingsDialogWindow::BrowseWallpaperPath(bool is_portrait) {
    if (browse_modal_open_ || ctx_.configCenter == nullptr) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const auto cur_theme = ctx_.configCenter->GetThemeConfig();
    std::wstring init_path = is_portrait
        ? cur_theme.wallpaper.wallpaper_portrait
        : cur_theme.wallpaper.wallpaper_landscape;
    if (!is_portrait && init_path.empty() && ctx_.themeManager != nullptr) {
        init_path = ctx_.themeManager->GetResolvedTheme().landscape_wallpaper_path;
    }
    const std::wstring title(
        is_portrait
            ? TrZhEn(L"选择竖屏桌面壁纸", L"Select Portrait Wallpaper")
            : TrZhEn(L"选择横屏桌面壁纸", L"Select Landscape Wallpaper"));

    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), false, title, init_path);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    auto updated = ctx_.configCenter->GetThemeConfig();
    if (is_portrait) {
        updated.wallpaper.wallpaper_portrait = *picked;
    } else {
        SetSystemDesktopWallpaper(*picked);
        updated.wallpaper.wallpaper_landscape = *picked;
    }
    (void)ctx_.configCenter->SaveThemeConfig(updated, true);
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(true);
    }
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::BrowseAndAddCustomScanFolder() {
    if (browse_modal_open_ || ctx_.configCenter == nullptr) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const std::wstring title(
        TrZhEn(L"选择启动器扫描目录 (支持 .lnk 与 .exe)", L"Select Launcher Scan Folder (.lnk & .exe)"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), true, title, {});
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    auto cfg = ctx_.configCenter->GetConfig();
    auto roots = core::ResolveEffectiveLauncherScanRoots(cfg.launcher_plugin);
    for (const auto& existing : roots) {
        if (::_wcsicmp(existing.path.c_str(), picked->c_str()) == 0) {
            return;
        }
    }
    roots.push_back(core::LauncherCustomRoot{*picked, 2});
    cfg.launcher_plugin.scan_roots_customized = true;
    cfg.launcher_plugin.scan_roots = std::move(roots);
    cfg.launcher_plugin.custom_roots.clear();
    cfg.launcher_plugin.custom_paths.clear();
    cfg.launcher_plugin.disabled_default_sources.clear();
    (void)ctx_.configCenter->SaveConfig(cfg, true);
}

void SettingsDialogWindow::BrowseScreenCaptureSaveDir(bool is_record) {
    if (browse_modal_open_ || ctx_.configCenter == nullptr) {
        return;
    }

    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const auto cur_cfg = ctx_.configCenter->GetConfig().screen_capture_plugin;
    std::wstring initial_dir = is_record ? cur_cfg.record_save_dir : cur_cfg.snip_save_dir;
    if (initial_dir.empty()) {
        initial_dir = is_record
            ? QueryDefaultScreenRecordingsDirDisplay()
            : QueryDefaultScreenshotsDirDisplay();
    }

    const std::wstring title(is_record
        ? TrZhEn(L"选择录屏保存目录", L"Select Recording Save Folder")
        : TrZhEn(L"选择截图保存目录", L"Select Screenshot Save Folder"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), true, title, initial_dir);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    auto cfg = ctx_.configCenter->GetConfig();
    if (is_record) {
        cfg.screen_capture_plugin.record_save_dir = *picked;
    } else {
        cfg.screen_capture_plugin.snip_save_dir = *picked;
    }
    (void)ctx_.configCenter->SaveConfig(cfg, true);
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::OpenConfigFolderInFileManager() {
    if (ctx_.configCenter == nullptr || ctx_.eventBus == nullptr) {
        return;
    }
    events::RequestNavigateAndSelectEvent nav{};
    nav.folderOrVirtualPath = ctx_.configCenter->GetConfigDir().wstring();
    nav.forceNewWindow = false;
    nav.openInNewTab = true;
    HideDialog(true);
    ctx_.eventBus->Publish(nav);
}

void SettingsDialogWindow::OpenLogsFolderInFileManager() {
    if (ctx_.eventBus == nullptr) {
        return;
    }
    const std::wstring logs_dir = Logger::EnsureLogsDirectory();
    if (logs_dir.empty()) {
        return;
    }
    events::RequestNavigateAndSelectEvent nav{};
    nav.folderOrVirtualPath = logs_dir;
    nav.forceNewWindow = false;
    nav.openInNewTab = true;
    HideDialog(true);
    ctx_.eventBus->Publish(nav);
}

void SettingsDialogWindow::ClearLogsAndDumpsWithToast() {
    const ClearLogsResult res = Logger::Instance().ClearLogsAndDumps();
    if (res.removed_files == 0 && res.truncated_files == 0) {
        ShowToastInfo(std::wstring(TrZhEn(
            L"当前没有可清理的日志或转储文件",
            L"No logs or crash dumps to clear")));
        return;
    }

    std::wstring size_str;
    if (res.freed_bytes >= 1024ULL * 1024ULL) {
        size_str = std::format(L"{:.1f} MB", static_cast<double>(res.freed_bytes) / (1024.0 * 1024.0));
    } else if (res.freed_bytes >= 1024ULL) {
        size_str = std::format(L"{:.1f} KB", static_cast<double>(res.freed_bytes) / 1024.0);
    } else {
        size_str = std::format(L"{} B", res.freed_bytes);
    }

    ShowToastInfo(
        I18n::IsEnglish()
            ? std::format(L"Cleared logs and dumps (freed {})", size_str)
            : ZhUiStr(std::format(L"已清理日志与转储文件（释放 {}）", size_str)));
}

void SettingsDialogWindow::ExecuteConfirmedRestoreDefaults() {
    active_modal_ = OverlayModalKind::None;
    if (root_widget_) {
        root_widget_->SetColorPickerInputsVisible(false);
    }
    if (ctx_.configCenter == nullptr) {
        return;
    }

    const bool ok = ctx_.configCenter->RestoreDefaultConfigs(true);
    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(true);
    }
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid() && !in_paint_) {
        ScopedFlagGuard paint_guard(in_paint_);
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }

    if (ok) {
        ShowToastInfo(std::wstring(TrZhEn(
            L"已恢复默认配置",
            L"Default configuration restored")));
    } else {
        ShowToastWarning(std::wstring(TrZhEn(
            L"恢复默认配置时部分文件写入失败",
            L"Failed to write some default configuration files")));
    }
}

void SettingsDialogWindow::RequestHostRestart() {
    HideDialog(true);
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestHostExitEvent{HostExitCode::RestartRequested});
    }
}

void SettingsDialogWindow::ExecuteConfirmedUninstall() {
    if (uninstall_launched_) {
        return;
    }

    const std::filesystem::path script_path = ResolveDeployedUninstallScriptPath();
    if (script_path.empty()) {
        if (mode_ == DialogMode::StandaloneUninstall) {
            HideDialog(true);
        } else {
            active_modal_ = OverlayModalKind::None;
            if (root_widget_) {
                root_widget_->Invalidate();
            }
        }
        ShowToastWarning(std::wstring(TrZhEn(
            L"未在部署目录找到 Uninstall.ps1 卸载脚本",
            L"Uninstall.ps1 was not found in the deployment directory")));
        return;
    }

    uninstall_launched_ = true;
    const bool keep_cfg = keep_user_config_;
    HideDialog(true);

    wchar_t sys_dir_buf[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir_buf, MAX_PATH);
    const std::filesystem::path sys_dir =
        (sys_len > 0 && sys_len < MAX_PATH)
            ? std::filesystem::path(std::wstring_view(sys_dir_buf, sys_len))
            : std::filesystem::path(L"C:\\Windows\\System32");

    std::filesystem::path ps_exe = sys_dir / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    std::error_code ec;
    if (!std::filesystem::exists(ps_exe, ec)) {
        ps_exe = L"powershell.exe";
    }

    std::wstring args = L"-NoProfile -ExecutionPolicy Bypass -File \"";
    args += script_path.wstring();
    args += L"\"";
    if (keep_cfg) {
        args += L" -KeepUserConfig";
    }

    os::LaunchRequest req{};
    req.target = ps_exe.wstring();
    req.arguments = std::move(args);
    req.working_dir = sys_dir.wstring();
    req.kind = os::LaunchTargetKind::Win32App;
    req.show_cmd = SW_SHOWNORMAL;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

void SettingsDialogWindow::SetUpdateService(UpdateService* update_service) noexcept {
    update_service_ = update_service;
    if (update_service_ != nullptr) {
        update_snapshot_ = update_service_->GetSnapshot();
    }
}

void SettingsDialogWindow::OnUpdateStateChanged(const UpdateSnapshot& snapshot) {
    update_snapshot_ = snapshot;
    if (active_modal_ == OverlayModalKind::UpdateDeployConfirm &&
        snapshot.state != UpdateState::ReadyToDeploy) {
        active_modal_ = OverlayModalKind::None;
    }
    if (is_visible_ && mode_ == DialogMode::FullSettings && active_tab_ == NavTab::System && root_widget_) {
        root_widget_->RebuildRows();
        if (surface_.IsValid() && !in_paint_) {
            ScopedFlagGuard paint_guard(in_paint_);
            surface_.Invalidate();
            widget_host_.RenderToSurface();
        }
    }
}

void SettingsDialogWindow::StartEnhancedOcrDownload() {
    auto& mgr = os::OcrModelManager::Instance();
    if (!mgr.IsRuntimeAvailable()) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"系统缺少 onnxruntime.dll，无法启用离线 OCR",
            L"System onnxruntime.dll unavailable; cannot enable offline OCR")));
        return;
    }

    if (mgr.AreModelsInstalled()) {
        if (ctx_.configCenter) {
            auto cfg = ctx_.configCenter->GetConfig();
            cfg.screen_capture_plugin.use_enhanced_ocr = true;
            (void)ctx_.configCenter->SaveConfig(cfg, true);
        }
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
        return;
    }

    auto alive = alive_token_;
    core::EventBus* bus = ctx_.eventBus;
    auto cb = [this, alive, bus](const os::OcrDownloadSnapshot& snap) {
        if (!bus || !alive || !alive->alive.load(std::memory_order_acquire)) {
            return;
        }
        bus->PostCallbackToMainThread([this, alive, snap]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire)) {
                return;
            }
            OnOcrDownloadProgressMainThread(snap);
        });
    };

    mgr.StartDownload(std::move(cb));
    ocr_download_snapshot_ = mgr.GetSnapshot();
    if (root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::OnOcrDownloadProgressMainThread(const os::OcrDownloadSnapshot& snap) {
    const auto prev_state = ocr_download_snapshot_.state;
    ocr_download_snapshot_ = snap;

    if (snap.state == os::OcrDownloadState::Ready && prev_state != os::OcrDownloadState::Ready) {
        if (ctx_.configCenter) {
            auto cfg = ctx_.configCenter->GetConfig();
            cfg.screen_capture_plugin.use_enhanced_ocr = true;
            (void)ctx_.configCenter->SaveConfig(cfg, true);
        }
        ShowToastInfo(std::wstring(TrZhEn(
            L"PP-OCRv5 离线引擎已下载并启用",
            L"PP-OCRv5 offline OCR engine downloaded and enabled")));
    } else if (snap.state == os::OcrDownloadState::Failed && prev_state != os::OcrDownloadState::Failed) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"PP-OCRv5 模型下载失败，当前继续使用系统 OCR",
            L"PP-OCRv5 download failed; continuing with system OCR")));
    } else if (snap.state == os::OcrDownloadState::Cancelled && prev_state != os::OcrDownloadState::Cancelled) {
        ShowToastInfo(std::wstring(TrZhEn(
            L"已取消模型下载",
            L"Model download cancelled")));
    }

    if (is_visible_ && mode_ == DialogMode::FullSettings && active_tab_ == NavTab::Launcher && root_widget_) {
        root_widget_->RebuildRows();
        if (surface_.IsValid() && !in_paint_) {
            ScopedFlagGuard paint_guard(in_paint_);
            surface_.Invalidate();
            widget_host_.RenderToSurface();
        }
    }
}

void SettingsDialogWindow::ExecuteConfirmedUpdateDeploy() {
    active_modal_ = OverlayModalKind::None;
    if (update_service_ == nullptr) {
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        return;
    }

    if (update_service_->LaunchHotDeploy()) {
        HideDialog(true);
    } else {
        update_snapshot_ = update_service_->GetSnapshot();
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
        ShowToastWarning(std::wstring(TrZhEn(
            L"启动更新部署失败，请重新下载更新包",
            L"Failed to launch update deployment, please download again")));
    }
}

void SettingsDialogWindow::ShowInlineToast(
    InlineToastKind kind,
    std::wstring message,
    uint32_t duration_ms) {
    if (message.empty()) {
        return;
    }
    if (is_visible_ && IsValid() && root_widget_ != nullptr) {
        inline_toast_kind_ = kind;
        inline_toast_message_ = std::move(message);
        (void)::SetTimer(GetHwnd(), kInlineToastTimerId, duration_ms, nullptr);
        root_widget_->Invalidate();
        if (surface_.IsValid() && !in_paint_) {
            ScopedFlagGuard paint_guard(in_paint_);
            widget_host_.RenderToSurface();
        }
        return;
    }

    if (ctx_.eventBus == nullptr) {
        return;
    }
    events::ShowMiniOsdEvent toast{};
    toast.kind = (kind == InlineToastKind::Warning)
        ? events::MiniOsdKind::ToastWarning
        : events::MiniOsdKind::ToastSuccess;
    toast.messageText = std::move(message);
    toast.durationMs = duration_ms;
    ctx_.eventBus->Publish(toast);
}

void SettingsDialogWindow::DismissInlineToast() {
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kInlineToastTimerId);
    }
    if (inline_toast_kind_ == InlineToastKind::None && inline_toast_message_.empty()) {
        return;
    }
    inline_toast_kind_ = InlineToastKind::None;
    inline_toast_message_.clear();
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_visible_ && surface_.IsValid() && !in_paint_) {
        ScopedFlagGuard paint_guard(in_paint_);
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::ShowToastWarning(std::wstring message) {
    ShowInlineToast(InlineToastKind::Warning, std::move(message), 3200);
}

void SettingsDialogWindow::ShowToastInfo(std::wstring message) {
    ShowInlineToast(InlineToastKind::Info, std::move(message), 2600);
}

void SettingsDialogWindow::RefreshRecordingGpusAsync() {
    recording_gpus_loading_ = true;
    const uint64_t req_seq = ++recording_gpus_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            std::vector<os::GpuAdapterOption> adapters = os::EnumerateEncodingGpuAdapters(true);
            const bool sw_hevc = os::HasSoftwareHevcEncoder();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, adapters = std::move(adapters), sw_hevc]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != recording_gpus_seq_) {
                        return;
                    }
                    recording_gpu_adapters_ = std::move(adapters);
                    recording_sw_hevc_supported_ = sw_hevc;
                    recording_gpus_loaded_ = true;
                    recording_gpus_loading_ = false;
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Launcher && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        recording_gpu_adapters_ = os::EnumerateEncodingGpuAdapters(true);
        recording_sw_hevc_supported_ = os::HasSoftwareHevcEncoder();
        recording_gpus_loaded_ = true;
        recording_gpus_loading_ = false;
    }
}

void SettingsDialogWindow::RefreshDefenderStatusAsync() {
    if (!os::IsDefenderAvailable()) {
        return;
    }
    defender_status_loading_ = true;
    const uint64_t req_seq = ++defender_status_seq_;
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq]() {
            os::DefenderStatusSnapshot snap = os::QueryDefenderStatusSnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != defender_status_seq_) {
                        return;
                    }
                    defender_status_ = std::move(snap);
                    defender_status_loaded_ = true;
                    defender_status_loading_ = false;
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        defender_status_ = os::QueryDefenderStatusSnapshot();
        defender_status_loaded_ = true;
        defender_status_loading_ = false;
    }
}

void SettingsDialogWindow::LoadDefenderAdminSnapshotAsync() {
    if (!os::IsDefenderAvailable() || defender_admin_loading_) {
        return;
    }
    defender_admin_loading_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderAdminSnapshot snap = os::QueryDefenderAdminSnapshotElevated();
            bus->PostCallbackToMainThread(
                [this, weak_alive, snap = std::move(snap)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    defender_admin_loading_ = false;
                    if (snap.ok) {
                        defender_admin_ = std::move(snap);
                    } else if (!snap.user_cancelled) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"加载隔离区与排除项失败",
                            L"Failed to load quarantine & exclusions")));
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::RunDefenderScanAsync(int scan_type, std::wstring target_path) {
    if (!os::IsDefenderAvailable() || defender_scan_running_ || defender_op_busy_) {
        return;
    }
    defender_scan_running_ = true;
    defender_busy_label_ = (scan_type == 2)
        ? std::wstring(TrZhEn(L"正在全盘扫描...", L"Running full scan..."))
        : ((scan_type == 3)
               ? std::wstring(TrZhEn(L"正在扫描所选目标...", L"Scanning target..."))
               : std::wstring(TrZhEn(L"正在快速扫描...", L"Running quick scan...")));
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, scan_type, target_path = std::move(target_path)]() {
            os::DefenderOpResult res{};
            if (scan_type == 2) {
                res = os::RunDefenderFullScan();
            } else if (scan_type == 3) {
                res = os::RunDefenderCustomScan(target_path);
            } else {
                res = os::RunDefenderQuickScan();
            }
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_scan_running_ = false;
                defender_busy_label_.clear();
                if (res.ok && res.exit_code == 0) {
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"扫描完成，未发现威胁",
                        L"Scan finished — no threats found")));
                } else if (res.ok && res.exit_code == 2) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"扫描发现威胁，请查看拦截记录或隔离区",
                        L"Threats detected — check history or quarantine")));
                } else {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"扫描已取消或未能完成",
                        L"Scan cancelled or failed")));
                }
                RefreshDefenderStatusAsync();
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::RunDefenderSignatureUpdateAsync() {
    if (!os::IsDefenderAvailable() || defender_op_busy_ || defender_scan_running_) {
        return;
    }
    defender_op_busy_ = true;
    defender_busy_label_ = std::wstring(TrZhEn(
        L"正在更新病毒库...",
        L"Updating definitions..."));
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderOpResult res = os::RunDefenderSignatureUpdate();
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                defender_busy_label_.clear();
                if (res.ok) {
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"病毒库定义已是最新",
                        L"Defender definitions are up to date")));
                } else {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"病毒库更新失败，请检查网络连接",
                        L"Definition update failed — check network")));
                }
                RefreshDefenderStatusAsync();
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::CancelDefenderScanAsync() {
    if (!os::IsDefenderAvailable() || !defender_scan_running_) {
        return;
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderOpResult res = os::CancelDefenderScanElevated();
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                if (res.ok) {
                    ShowToastInfo(std::wstring(TrZhEn(L"已请求取消扫描", L"Scan cancellation requested")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(L"取消扫描失败", L"Failed to cancel scan")));
                }
            });
        });
    }
}

void SettingsDialogWindow::RestoreDefenderQuarantineItemAsync(
    os::DefenderQuarantineItem item,
    bool also_add_exclusion) {
    if (!os::IsDefenderAvailable() || defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, item = std::move(item), also_add_exclusion]() {
            os::DefenderOpResult res = os::RestoreQuarantinedItemElevated(item, also_add_exclusion);
            bus->PostCallbackToMainThread([this, weak_alive, item, also_add_exclusion, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    // Remove restored entry from local cached list immediately without a 2nd UAC prompt
                    auto& q = defender_admin_.quarantine_items;
                    q.erase(
                        std::remove_if(
                            q.begin(),
                            q.end(),
                            [&](const os::DefenderQuarantineItem& cur) {
                                return cur.raw_resource == item.raw_resource &&
                                       cur.threat_name == item.threat_name;
                            }),
                        q.end());
                    if (also_add_exclusion && !item.file_path.empty()) {
                        const bool dup = std::any_of(
                            defender_admin_.exclusion_paths.begin(),
                            defender_admin_.exclusion_paths.end(),
                            [&](const std::wstring& p) {
                                return ::_wcsicmp(p.c_str(), item.file_path.c_str()) == 0;
                            });
                        if (!dup) {
                            defender_admin_.exclusion_paths.push_back(item.file_path);
                        }
                    }
                    ShowToastInfo(std::wstring(also_add_exclusion
                        ? TrZhEn(L"已还原文件并加入排除路径", L"Item restored and added to exclusions")
                        : TrZhEn(L"已从隔离区还原该文件", L"Item restored from quarantine")));
                    RefreshDefenderStatusAsync();
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"还原隔离文件失败（目标目录可能不存在或权限不足）",
                        L"Failed to restore quarantined item")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::RestoreAllDefenderQuarantineAsync() {
    if (!os::IsDefenderAvailable() || defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
            os::DefenderOpResult res = os::RestoreAllQuarantinedItemsElevated();
            bus->PostCallbackToMainThread([this, weak_alive, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    defender_admin_.quarantine_items.clear();
                    ShowToastInfo(std::wstring(TrZhEn(
                        L"已尝试还原全部隔离文件",
                        L"All quarantined items restored")));
                    RefreshDefenderStatusAsync();
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"批量还原隔离文件失败",
                        L"Failed to restore all quarantined items")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::BrowseAndScanDefenderTarget(bool pick_folder) {
    if (browse_modal_open_ || !os::IsDefenderAvailable() || defender_scan_running_ || defender_op_busy_) {
        return;
    }
    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const std::wstring title(pick_folder
        ? TrZhEn(L"选择要扫描的文件夹", L"Select folder to scan")
        : TrZhEn(L"选择要扫描的文件", L"Select file to scan"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), pick_folder, title, {}, /*images_only=*/false);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }
    RunDefenderScanAsync(3, *picked);
}

void SettingsDialogWindow::BrowseAndAddDefenderExclusion(bool pick_folder) {
    if (browse_modal_open_ || !os::IsDefenderAvailable() || defender_op_busy_) {
        return;
    }
    ScopedFlagGuard modal_guard(browse_modal_open_);
    used_shell_file_dialog_ = true;

    const std::wstring title(pick_folder
        ? TrZhEn(L"选择要加入排除项的文件夹", L"Select folder to exclude")
        : TrZhEn(L"选择要加入排除项的文件", L"Select file to exclude"));
    const auto picked = RunShellFileOrFolderDialog(GetHwnd(), pick_folder, title, {}, /*images_only=*/false);
    ::CoFreeUnusedLibrariesEx(0, 0);

    if (!picked.has_value() || picked->empty()) {
        return;
    }

    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        std::wstring path = *picked;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, path = std::move(path)]() {
            os::DefenderOpResult res = os::ModifyDefenderExclusionElevated(
                os::DefenderExclusionKind::Path, true, path);
            bus->PostCallbackToMainThread([this, weak_alive, path, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    if (defender_admin_.loaded) {
                        const bool dup = std::any_of(
                            defender_admin_.exclusion_paths.begin(),
                            defender_admin_.exclusion_paths.end(),
                            [&](const std::wstring& p) {
                                return ::_wcsicmp(p.c_str(), path.c_str()) == 0;
                            });
                        if (!dup) {
                            defender_admin_.exclusion_paths.push_back(path);
                        }
                    }
                    ShowToastInfo(std::wstring(TrZhEn(L"已添加排除项", L"Exclusion added")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(L"添加排除项失败", L"Failed to add exclusion")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::RemoveDefenderExclusionAsync(
    os::DefenderExclusionKind kind,
    std::wstring value) {
    if (!os::IsDefenderAvailable() || defender_op_busy_ || value.empty()) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, kind, value = std::move(value)]() {
            os::DefenderOpResult res = os::ModifyDefenderExclusionElevated(kind, false, value);
            bus->PostCallbackToMainThread([this, weak_alive, kind, value, res = std::move(res)]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                defender_op_busy_ = false;
                if (res.ok) {
                    auto& vec = (kind == os::DefenderExclusionKind::Process)
                        ? defender_admin_.exclusion_processes
                        : ((kind == os::DefenderExclusionKind::Extension)
                               ? defender_admin_.exclusion_extensions
                               : defender_admin_.exclusion_paths);
                    vec.erase(
                        std::remove_if(
                            vec.begin(),
                            vec.end(),
                            [&](const std::wstring& item) {
                                return ::_wcsicmp(item.c_str(), value.c_str()) == 0;
                            }),
                        vec.end());
                    ShowToastInfo(std::wstring(TrZhEn(L"已移除排除项", L"Exclusion removed")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(L"移除排除项失败", L"Failed to remove exclusion")));
                }
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });
        });
    }
}

void SettingsDialogWindow::SetDefenderPreferenceAsync(
    std::wstring pref_key,
    int32_t value,
    std::wstring display_label) {
    if (!os::IsDefenderAvailable() || defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, pref_key = std::move(pref_key), value, display_label = std::move(display_label)]() {
                os::DefenderOpResult res = os::SetDefenderPreferenceElevated(pref_key, value);
                bus->PostCallbackToMainThread([this, weak_alive, display_label, res = std::move(res)]() {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    defender_op_busy_ = false;
                    if (!res.ok) {
                        if (res.tamper_blocked) {
                            ShowToastWarning(std::wstring(TrZhEn(
                                L"系统篡改防护已阻止修改该项设置",
                                L"Blocked by Windows Tamper Protection")));
                        } else if (!res.user_cancelled) {
                            ShowToastWarning(I18n::IsEnglish()
                                ? std::format(L"Failed to update {}", display_label)
                                : ZhUiStr(std::format(L"修改失败：{}", display_label)));
                        }
                    }
                    RefreshDefenderStatusAsync();
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::Security && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
            });
    }
}

void SettingsDialogWindow::DismissSecurityHealthAlertAsync(
    os::SecurityHealthPillar pillar,
    uint32_t status_code) {
    if (defender_op_busy_) {
        return;
    }
    defender_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::Security) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, pillar, status_code]() {
            os::DefenderOpResult res = os::DismissSecurityHealthAlert(pillar, status_code);
            bus->PostCallbackToMainThread(
                [this, weak_alive, pillar, status_code, res = std::move(res)]() {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    defender_op_busy_ = false;
                    if (res.ok) {
                        auto& alerts = defender_status_.security_health_alerts;
                        alerts.erase(
                            std::remove_if(
                                alerts.begin(),
                                alerts.end(),
                                [pillar, status_code](const os::SecurityHealthAlert& a) {
                                    return a.pillar == pillar && a.status_code == status_code;
                                }),
                            alerts.end());
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"已忽略该安全提醒",
                            L"Security alert dismissed")));
                        if (root_widget_ && active_tab_ == NavTab::Security) {
                            root_widget_->RebuildRows();
                        }
                        RefreshDefenderStatusAsync();
                    } else if (!res.user_cancelled) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"忽略安全提醒失败",
                            L"Failed to dismiss security alert")));
                        if (root_widget_ && active_tab_ == NavTab::Security) {
                            root_widget_->RebuildRows();
                        }
                    } else if (root_widget_ && active_tab_ == NavTab::Security) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    } else {
        const os::DefenderOpResult res = os::DismissSecurityHealthAlert(pillar, status_code);
        defender_op_busy_ = false;
        if (res.ok) {
            RefreshDefenderStatusAsync();
        }
    }
}

void SettingsDialogWindow::LaunchWindowsFirewallCpl() {
    HideDialog(true);
    os::LaunchRequest req{};
    req.target = L"control.exe";
    req.arguments = L"firewall.cpl";
    req.kind = os::LaunchTargetKind::Win32App;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

void SettingsDialogWindow::RefreshWindowsUpdateSnapshotAsync(bool online_scan) {
    // Immediate fast registry snapshot (<5ms) so Pause / Policies / Pending Reboot appear instantly
    wu_policy_ = os::QueryWindowsUpdatePolicySnapshot();
    if (online_scan) {
        if (wu_scanning_online_ || wu_installing_ || wu_op_busy_) {
            return;
        }
        wu_scanning_online_ = true;
    } else {
        if (wu_installing_ || wu_scanning_online_ || wu_loading_) {
            return;
        }
        wu_loading_ = true;
    }

    auto cancel_tok = std::make_shared<std::atomic<bool>>(false);
    wu_cancel_token_ = cancel_tok;
    const uint64_t req_seq = ++wu_query_seq_;

    if (is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, req_seq, online_scan, cancel_tok]() {
            os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
            os::WindowsUpdateCatalogSnapshot cat =
                os::QueryWindowsUpdateCatalogSnapshot(online_scan, cancel_tok.get());
            std::vector<os::UninstallableKbItem> uninst = os::QueryUninstallableUpdates();

            bus->PostCallbackToMainThread(
                [this, weak_alive, req_seq, online_scan,
                 pol = std::move(pol),
                 cat = std::move(cat),
                 uninst = std::move(uninst)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                        req_seq != wu_query_seq_) {
                        return;
                    }
                    wu_loading_ = false;
                    wu_scanning_online_ = false;
                    wu_policy_ = std::move(pol);
                    wu_uninstallable_ = std::move(uninst);

                    if (cat.cancelled) {
                        ShowToastInfo(std::wstring(TrZhEn(L"已取消检查更新", L"Update check cancelled")));
                    } else if (cat.query_succeeded) {
                        wu_catalog_ = std::move(cat);
                        wu_loaded_ = true;
                        // Keep only still-present selections; on fresh scan auto-select non-drivers if none selected
                        std::vector<std::wstring> kept;
                        for (const auto& u : wu_catalog_.pending_updates) {
                            if (std::find(wu_selected_ids_.begin(), wu_selected_ids_.end(), u.update_id) !=
                                wu_selected_ids_.end()) {
                                kept.push_back(u.update_id);
                            }
                        }
                        if (kept.empty() && !wu_catalog_.pending_updates.empty()) {
                            for (const auto& u : wu_catalog_.pending_updates) {
                                if (u.category != os::WindowsUpdateCategory::Driver) {
                                    kept.push_back(u.update_id);
                                }
                            }
                            if (kept.empty()) {
                                for (const auto& u : wu_catalog_.pending_updates) {
                                    kept.push_back(u.update_id);
                                }
                            }
                        }
                        wu_selected_ids_ = std::move(kept);

                        if (online_scan) {
                            if (wu_catalog_.pending_updates.empty()) {
                                const bool needs_reboot =
                                    (wu_policy_.pending_reboot != os::PendingUpdateRebootState::None) ||
                                    wu_catalog_.wua_reboot_required ||
                                    !wu_catalog_.pending_reboot_updates.empty();
                                ShowToastInfo(needs_reboot
                                    ? std::wstring(TrZhEn(
                                          L"暂无新更新，已安装的更新需重启后生效",
                                          L"No new updates — restart required to finish installed updates"))
                                    : std::wstring(TrZhEn(
                                          L"检查完成，当前已是最新",
                                          L"Up to date — no new updates found")));
                            } else {
                                ShowToastInfo(I18n::IsEnglish()
                                    ? std::format(L"Found {} available update(s)", wu_catalog_.pending_updates.size())
                                    : ZhUiStr(std::format(L"发现 {} 项可用更新", wu_catalog_.pending_updates.size())));
                            }
                        }
                    } else if (online_scan) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"检查更新失败，请检查网络连接或稍后重试",
                            L"Failed to check for updates")));
                    }

                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::CancelWindowsUpdateScanOrInstall() {
    if (wu_cancel_token_) {
        wu_cancel_token_->store(true, std::memory_order_release);
    }
    ShowToastInfo(std::wstring(TrZhEn(L"正在取消当前操作...", L"Cancelling...")));
}

void SettingsDialogWindow::SetWindowsUpdatePauseAsync(
    int32_t days,
    bool extend_from_current,
    bool then_scan) {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    wu_op_busy_ = true;
    wu_busy_label_ = (days <= 0)
        ? std::wstring(TrZhEn(L"正在恢复更新...", L"Resuming updates..."))
        : std::wstring(TrZhEn(L"正在应用暂停设置...", L"Applying pause setting..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, days, extend_from_current, then_scan]() {
            os::WindowsUpdateOpResult res = os::SetWindowsUpdatePauseDays(days, extend_from_current);
            os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, days, then_scan, res = std::move(res), pol = std::move(pol)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    wu_op_busy_ = false;
                    wu_busy_label_.clear();
                    wu_policy_ = std::move(pol);
                    if (!wu_policy_draft_dirty_) {
                        SyncWuPolicyDraftFromSnapshot();
                    }

                    if (res.ok) {
                        if (then_scan) {
                            RefreshWindowsUpdateSnapshotAsync(true);
                            return;
                        }
                    } else if (!res.user_cancelled) {
                        ShowToastWarning(std::wstring(TrZhEn(
                            L"修改暂停更新状态失败",
                            L"Failed to update pause state")));
                    }

                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::SetWindowsUpdateUxPrefAsync(
    std::wstring pref_key,
    int32_t v1,
    int32_t v2) {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    wu_op_busy_ = true;
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, pref_key = std::move(pref_key), v1, v2]() {
                os::WindowsUpdateOpResult res = os::SetWindowsUpdateUxPreference(pref_key, v1, v2);
                os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, res = std::move(res), pol = std::move(pol)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                        wu_op_busy_ = false;
                        wu_policy_ = std::move(pol);
                        if (!wu_policy_draft_dirty_) {
                            SyncWuPolicyDraftFromSnapshot();
                        }
                        if (!res.ok && !res.user_cancelled) {
                            ShowToastWarning(std::wstring(TrZhEn(
                                L"保存更新偏好失败",
                                L"Failed to save update preference")));
                        }
                        if (is_visible_ && mode_ == DialogMode::FullSettings &&
                            active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                            root_widget_->RebuildRows();
                        }
                    });
            });
    }
}

void SettingsDialogWindow::SyncWuPolicyDraftFromSnapshot() {
    wu_policy_draft_.au_options = (wu_policy_.au_options == 2 || wu_policy_.au_options == 3)
        ? wu_policy_.au_options
        : 0;
    wu_policy_draft_.defer_quality_days = std::clamp(wu_policy_.defer_quality_days, 0, 30);
    wu_policy_draft_.target_release_locked = wu_policy_.target_release_locked;
    wu_policy_draft_.target_release_version = wu_policy_.target_release_version;
    wu_policy_draft_.exclude_drivers = wu_policy_.exclude_drivers;
    wu_policy_draft_.p2p_delivery_disabled = wu_policy_.p2p_delivery_disabled;
    wu_policy_draft_dirty_ = false;
}

bool SettingsDialogWindow::HasWuPolicyDraftChanges() const noexcept {
    const int32_t live_au = (wu_policy_.au_options == 2 || wu_policy_.au_options == 3)
        ? wu_policy_.au_options
        : 0;
    const int32_t live_defer = std::clamp(wu_policy_.defer_quality_days, 0, 30);
    if (wu_policy_draft_.au_options != live_au ||
        wu_policy_draft_.defer_quality_days != live_defer ||
        wu_policy_draft_.target_release_locked != wu_policy_.target_release_locked ||
        wu_policy_draft_.exclude_drivers != wu_policy_.exclude_drivers ||
        wu_policy_draft_.p2p_delivery_disabled != wu_policy_.p2p_delivery_disabled) {
        return true;
    }
    if (wu_policy_draft_.target_release_locked &&
        wu_policy_draft_.target_release_version != wu_policy_.target_release_version) {
        return true;
    }
    return false;
}

void SettingsDialogWindow::UpdateWuPolicyDraft(
    const std::function<void(os::WindowsUpdatePolicyBatch&)>& mutator) {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    if (!wu_policy_draft_dirty_) {
        SyncWuPolicyDraftFromSnapshot();
    }
    mutator(wu_policy_draft_);
    wu_policy_draft_dirty_ = HasWuPolicyDraftChanges();
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::DiscardWuPolicyDraft() {
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    SyncWuPolicyDraftFromSnapshot();
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::ApplyWindowsUpdatePolicyBatchAsync(std::function<void()> on_applied) {
    if (wu_op_busy_ || wu_installing_ || !wu_policy_draft_dirty_) {
        return;
    }
    const os::WindowsUpdatePolicyBatch batch = wu_policy_draft_;
    wu_op_busy_ = true;
    wu_busy_label_ = std::wstring(TrZhEn(L"正在应用更新策略...", L"Applying update policies..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }
    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, batch, on_applied = std::move(on_applied)]() mutable {
            os::WindowsUpdateOpResult res = os::ApplyWindowsUpdatePoliciesBatchElevated(batch);
            os::WindowsUpdatePolicySnapshot pol = os::QueryWindowsUpdatePolicySnapshot();
            bus->PostCallbackToMainThread(
                [this, weak_alive, res = std::move(res), pol = std::move(pol),
                 on_applied = std::move(on_applied)]() mutable {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    wu_op_busy_ = false;
                    wu_busy_label_.clear();
                    wu_policy_ = std::move(pol);
                    if (res.ok) {
                        SyncWuPolicyDraftFromSnapshot();
                        if (on_applied) {
                            on_applied();
                            return;
                        }
                    } else {
                        wu_policy_draft_dirty_ = HasWuPolicyDraftChanges();
                        if (!res.user_cancelled) {
                            ShowToastWarning(std::wstring(TrZhEn(
                                L"更新策略应用失败",
                                L"Failed to apply update policies")));
                        }
                    }
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
        });
    }
}

void SettingsDialogWindow::SwitchNavTabImmediate(NavTab next_tab) {
    if (active_tab_ == next_tab) {
        return;
    }
    active_tab_ = next_tab;
    if (next_tab == NavTab::Launcher) {
        if (!recording_gpus_loaded_ && !recording_gpus_loading_) {
            RefreshRecordingGpusAsync();
        }
    } else if (next_tab == NavTab::Display) {
        RefreshDisplaySnapshots();
        RefreshHardwareSnapshots();
    } else if (next_tab == NavTab::Security) {
        RefreshDefenderStatusAsync();
    } else if (next_tab == NavTab::WindowsUpdate) {
        RefreshWindowsUpdateSnapshotAsync(false);
    } else if (next_tab == NavTab::System) {
        RefreshSystemAndPowerSnapshots();
        if (update_service_ != nullptr) {
            update_snapshot_ = update_service_->GetSnapshot();
        }
    }
    if (root_widget_) {
        root_widget_->ResetScroll();
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::RequestSwitchNavTab(NavTab next_tab) {
    if (active_tab_ == next_tab || browse_modal_open_) {
        return;
    }
    if (mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::WindowsUpdate &&
        wu_policy_draft_dirty_ &&
        !wu_op_busy_ &&
        !wu_installing_ &&
        ui::MessageDialogWindow::IsInitialized()) {
        auto alive = alive_token_;
        ui::MessageDialogRequest req{};
        req.owner_hwnd = is_visible_ ? GetHwnd() : nullptr;
        req.tone = ui::MessageDialogTone::Warning;
        req.title = std::wstring(TrZhEn(L"有未应用的更新策略", L"Unapplied update policies"));
        req.message = std::wstring(TrZhEn(
            L"「更新策略」中有尚未应用的更改，是否立即应用（需要管理员权限）？",
            L"You have unapplied changes in Update policies. Apply them now (requires administrator permission)?"));
        req.buttons.push_back(ui::MessageDialogButton{
            3, std::wstring(TrZhEn(L"取消", L"Cancel")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            2, std::wstring(TrZhEn(L"放弃更改", L"Discard")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            1, std::wstring(TrZhEn(L"应用", L"Apply")), ui::MessageDialogButtonStyle::Primary});
        req.default_button_id = 1;
        req.cancel_button_id = 3;

        ui::MessageDialogResult mr{};
        {
            ScopedFlagGuard modal_guard(browse_modal_open_);
            mr = ui::MessageDialogWindow::ShowModal(req);
        }
        if (!alive || !alive->alive.load(std::memory_order_acquire)) {
            return;
        }
        if (mr.button_id == 1) {
            ApplyWindowsUpdatePolicyBatchAsync([this, next_tab]() {
                SwitchNavTabImmediate(next_tab);
            });
            return;
        }
        if (mr.button_id == 2) {
            SyncWuPolicyDraftFromSnapshot();
            SwitchNavTabImmediate(next_tab);
            return;
        }
        return;
    }
    SwitchNavTabImmediate(next_tab);
}

void SettingsDialogWindow::RequestCloseWithUnsavedCheck() {
    if (browse_modal_open_) {
        return;
    }
    if (mode_ == DialogMode::FullSettings &&
        wu_policy_draft_dirty_ &&
        !wu_op_busy_ &&
        !wu_installing_ &&
        ui::MessageDialogWindow::IsInitialized()) {
        auto alive = alive_token_;
        ui::MessageDialogRequest req{};
        req.owner_hwnd = is_visible_ ? GetHwnd() : nullptr;
        req.tone = ui::MessageDialogTone::Warning;
        req.title = std::wstring(TrZhEn(L"有未应用的更新策略", L"Unapplied update policies"));
        req.message = std::wstring(TrZhEn(
            L"「更新策略」中有尚未应用的更改，关闭前是否立即应用（需要管理员权限）？",
            L"You have unapplied changes in Update policies. Apply them before closing (requires administrator permission)?"));
        req.buttons.push_back(ui::MessageDialogButton{
            3, std::wstring(TrZhEn(L"取消", L"Cancel")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            2, std::wstring(TrZhEn(L"放弃并关闭", L"Discard & close")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            1, std::wstring(TrZhEn(L"应用并关闭", L"Apply & close")), ui::MessageDialogButtonStyle::Primary});
        req.default_button_id = 1;
        req.cancel_button_id = 3;

        ui::MessageDialogResult mr{};
        {
            ScopedFlagGuard modal_guard(browse_modal_open_);
            mr = ui::MessageDialogWindow::ShowModal(req);
        }
        if (!alive || !alive->alive.load(std::memory_order_acquire)) {
            return;
        }
        if (mr.button_id == 1) {
            ApplyWindowsUpdatePolicyBatchAsync([this]() {
                HideDialog(true);
            });
            return;
        }
        if (mr.button_id == 2) {
            SyncWuPolicyDraftFromSnapshot();
            HideDialog(true);
            return;
        }
        return;
    }
    HideDialog(true);
}

void SettingsDialogWindow::InstallSelectedWindowsUpdatesAsync() {
    if (wu_installing_ || wu_op_busy_ || wu_scanning_online_) {
        return;
    }
    if (wu_policy_.is_paused) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"当前已暂停更新，请先点击「恢复更新」后再安装",
            L"Updates are paused — resume updates before installing")));
        return;
    }
    if (wu_selected_ids_.empty()) {
        ShowToastWarning(std::wstring(TrZhEn(
            L"请先勾选至少一项更新",
            L"Select at least one update first")));
        return;
    }

    wu_installing_ = true;
    wu_install_progress_ = {};
    wu_busy_label_ = std::wstring(TrZhEn(L"准备安装...", L"Preparing..."));
    auto cancel_tok = std::make_shared<std::atomic<bool>>(false);
    wu_cancel_token_ = cancel_tok;
    const std::vector<std::wstring> ids = wu_selected_ids_;

    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, ids, cancel_tok]() {
            auto progress_cb = [this, weak_alive, bus](const os::WindowsUpdateInstallProgress& prog) {
                bus->PostCallbackToMainThread([this, weak_alive, prog]() {
                    auto guard = weak_alive.lock();
                    if (!guard || !guard->alive.load(std::memory_order_acquire) || !wu_installing_) {
                        return;
                    }
                    wu_install_progress_ = prog;
                    if (is_visible_ && mode_ == DialogMode::FullSettings &&
                        active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                        root_widget_->RebuildRows();
                    }
                });
            };

            os::WindowsUpdateOpResult res =
                os::InstallSelectedWindowsUpdatesElevated(ids, progress_cb, cancel_tok.get());

            bus->PostCallbackToMainThread([this, weak_alive, ids, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                wu_installing_ = false;
                wu_busy_label_.clear();
                wu_install_progress_ = {};
                wu_policy_ = os::QueryWindowsUpdatePolicySnapshot();

                if (res.user_cancelled) {
                    ShowToastInfo(std::wstring(TrZhEn(L"已取消安装", L"Installation cancelled")));
                } else if (res.ok) {
                    if (res.failed_count == 0) {
                        auto is_installed_id = [&ids](const std::wstring& uid) {
                            return std::find(ids.begin(), ids.end(), uid) != ids.end();
                        };
                        wu_catalog_.pending_updates.erase(
                            std::remove_if(
                                wu_catalog_.pending_updates.begin(),
                                wu_catalog_.pending_updates.end(),
                                [&](const os::WindowsUpdateItem& it) { return is_installed_id(it.update_id); }),
                            wu_catalog_.pending_updates.end());
                        wu_selected_ids_.erase(
                            std::remove_if(
                                wu_selected_ids_.begin(),
                                wu_selected_ids_.end(),
                                [&](const std::wstring& uid) { return is_installed_id(uid); }),
                            wu_selected_ids_.end());
                    }
                    if (res.failed_count > 0) {
                        if (res.reboot_required) {
                            ShowToastWarning(I18n::IsEnglish()
                                ? std::format(
                                      L"Installed {} update(s), {} failed — restart required",
                                      res.installed_count,
                                      res.failed_count)
                                : ZhUiStr(std::format(
                                      L"已安装 {} 项更新，{} 项失败，重启后生效",
                                      res.installed_count,
                                      res.failed_count)));
                        } else {
                            ShowToastWarning(I18n::IsEnglish()
                                ? std::format(
                                      L"Installed {} update(s), {} failed",
                                      res.installed_count,
                                      res.failed_count)
                                : ZhUiStr(std::format(
                                      L"已安装 {} 项更新，{} 项失败",
                                      res.installed_count,
                                      res.failed_count)));
                        }
                    } else if (res.reboot_required) {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已安装，重启后生效",
                            L"Updates installed — restart required")));
                    } else {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已安装",
                            L"Updates installed")));
                    }
                } else {
                    ShowToastWarning(res.message.empty()
                        ? std::wstring(TrZhEn(
                              L"更新安装失败",
                              L"Failed to install updates"))
                        : res.message);
                }

                RefreshWindowsUpdateSnapshotAsync(false);
            });
        });
    }
}

void SettingsDialogWindow::SetWindowsUpdateHiddenAsync(std::wstring update_id, bool hide) {
    if (wu_op_busy_ || wu_installing_ || wu_scanning_online_) {
        return;
    }
    wu_op_busy_ = true;
    wu_busy_label_ = hide
        ? std::wstring(TrZhEn(L"正在隐藏所选更新...", L"Hiding update..."))
        : std::wstring(TrZhEn(L"正在恢复隐藏的更新...", L"Unhiding update..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, update_id = std::move(update_id), hide]() {
            os::WindowsUpdateOpResult res = os::SetWindowsUpdateHiddenElevated(update_id, hide);
            bus->PostCallbackToMainThread([this, weak_alive, hide, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                wu_op_busy_ = false;
                wu_busy_label_.clear();
                if (res.ok) {
                    ShowToastInfo(hide
                        ? std::wstring(TrZhEn(L"已隐藏该更新", L"Update hidden"))
                        : std::wstring(TrZhEn(L"已取消隐藏", L"Update unhidden")));
                } else if (!res.user_cancelled) {
                    ShowToastWarning(std::wstring(TrZhEn(
                        L"修改更新隐藏状态失败",
                        L"Failed to change hidden state")));
                }
                RefreshWindowsUpdateSnapshotAsync(false);
            });
        });
    }
}

void SettingsDialogWindow::ExecuteConfirmedWuUninstall() {
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    if (wu_op_busy_ || wu_installing_) {
        return;
    }
    const os::UninstallableKbItem item = wu_pending_uninstall_item_;
    wu_op_busy_ = true;
    wu_busy_label_ = !item.kb_digits.empty()
        ? (I18n::IsEnglish()
               ? std::format(L"Uninstalling KB{}...", item.kb_digits)
               : ZhUiStr(std::format(L"正在卸载 KB{}...", item.kb_digits)))
        : std::wstring(TrZhEn(L"正在卸载更新...", L"Uninstalling update..."));
    if (root_widget_ && active_tab_ == NavTab::WindowsUpdate) {
        root_widget_->RebuildRows();
    }

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta([this, weak_alive, bus, item]() {
            os::WindowsUpdateOpResult res = os::UninstallWindowsUpdateElevated(item);
            bus->PostCallbackToMainThread([this, weak_alive, item, res = std::move(res)]() mutable {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                    return;
                }
                wu_op_busy_ = false;
                wu_busy_label_.clear();
                wu_policy_ = os::QueryWindowsUpdatePolicySnapshot();
                if (is_visible_ && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::WindowsUpdate && root_widget_) {
                    root_widget_->RebuildRows();
                }

                if (res.ok) {
                    if (res.reboot_required) {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已卸载，重启后生效",
                            L"Update uninstalled — restart required")));
                    } else {
                        ShowToastInfo(std::wstring(TrZhEn(
                            L"更新已卸载",
                            L"Update uninstalled")));
                    }
                } else if (!res.user_cancelled) {
                    const uint32_t err_code = static_cast<uint32_t>(res.exit_code);
                    const std::wstring target_lbl = !item.kb_digits.empty()
                        ? std::format(L"KB{}", item.kb_digits)
                        : item.title;
                    constexpr uint32_t kCbsECannotRemove = 0x800F0825u;

                    if (ui::MessageDialogWindow::IsInitialized()) {
                        ui::MessageDialogRequest req{};
                        req.owner_hwnd = is_visible_ ? GetHwnd() : nullptr;
                        req.tone = ui::MessageDialogTone::Warning;
                        req.title = std::wstring(TrZhEn(L"无法卸载更新", L"Unable to uninstall update"));
                        req.detail_monospace = true;

                        if (err_code == kCbsECannotRemove && !res.message.empty()) {
                            req.message = I18n::IsEnglish()
                                ? std::format(
                                      L"Windows Servicing (CBS) blocked removing {} because one or more optional features installed or updated on top of it depend on this update. Remove the listed optional feature(s) in Windows Settings first, then uninstall this update.",
                                      target_lbl)
                                : ZhUiStr(std::format(
                                      L"Windows 组件服务 (CBS) 阻止了卸载 {}：以下在更新后安装或升级的可选功能依赖当前版本，需先在 Windows「可选功能」中移除它们，再卸载此更新。",
                                      target_lbl));
                            req.detail_box = I18n::IsEnglish()
                                ? std::format(
                                      L"Error code: 0x{:08X} (CBS_E_CANNOT_REMOVE)\nBlocking capability: {}",
                                      err_code,
                                      res.message)
                                : ZhUiStr(std::format(
                                      L"错误代码：0x{:08X} (CBS_E_CANNOT_REMOVE)\n依赖的可选功能：{}",
                                      err_code,
                                      res.message));
                        } else if (err_code == kCbsECannotRemove) {
                            req.message = I18n::IsEnglish()
                                ? std::format(
                                      L"Windows Servicing (CBS) does not allow uninstalling {}. This update is marked permanent or is required by another installed update or feature.",
                                      target_lbl)
                                : ZhUiStr(std::format(
                                      L"Windows 组件服务 (CBS) 不允许卸载 {}。该更新已被系统标记为永久组件，或被其他已安装的更新/功能依赖。",
                                      target_lbl));
                            req.detail_box = I18n::IsEnglish()
                                ? std::format(L"Error code: 0x{:08X} (CBS_E_CANNOT_REMOVE)", err_code)
                                : ZhUiStr(std::format(L"错误代码：0x{:08X} (CBS_E_CANNOT_REMOVE)", err_code));
                        } else {
                            req.message = I18n::IsEnglish()
                                ? std::format(
                                      L"Failed to uninstall {}. See %WINDIR%\\Logs\\CBS\\CBS.log for details.",
                                      target_lbl)
                                : ZhUiStr(std::format(
                                      L"卸载 {} 失败。可查看 %WINDIR%\\Logs\\CBS\\CBS.log 获取详细日志。",
                                      target_lbl));
                            req.detail_box = I18n::IsEnglish()
                                ? std::format(L"Error code: 0x{:08X}", err_code)
                                : ZhUiStr(std::format(L"错误代码：0x{:08X}", err_code));
                        }

                        req.buttons.push_back(ui::MessageDialogButton{
                            1,
                            std::wstring(TrZhEn(L"确定", L"OK")),
                            ui::MessageDialogButtonStyle::Primary});
                        req.default_button_id = 1;
                        req.cancel_button_id = 1;
                        {
                            ScopedFlagGuard modal_guard(browse_modal_open_);
                            (void)ui::MessageDialogWindow::ShowModal(req);
                        }
                        if (!guard->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                    } else {
                        ShowToastWarning(I18n::IsEnglish()
                            ? std::format(L"Uninstall failed (0x{:08X})", err_code)
                            : ZhUiStr(std::format(L"卸载失败 (0x{:08X})", err_code)));
                    }
                }

                RefreshWindowsUpdateSnapshotAsync(false);
            });
        });
    }
}

void SettingsDialogWindow::ExecuteConfirmedWuPowerAction(bool is_restart) {
    if (root_widget_) {
        root_widget_->CloseActiveModal();
    }
    HideDialog(true);
    if (is_restart) {
        (void)os::PowerAndSession::RestartAndInstallUpdates(false);
    } else {
        (void)os::PowerAndSession::ShutdownAndInstallUpdates();
    }
}

} // namespace liteshell::modules
