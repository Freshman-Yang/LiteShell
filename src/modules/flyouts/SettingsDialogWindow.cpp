#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

#include <dbt.h>
#include <winrt/base.h>

namespace liteshell::modules {

namespace settings_detail {

WallpaperPreviewLayout ComputeWallpaperPreviewLayout(
    float card_left,
    float card_right,
    float primary_aspect_raw,
    bool has_secondary,
    float desired_btn_w) noexcept {
    WallpaperPreviewLayout out{};
    const float card_w = (std::max)(220.0f, card_right - card_left);
    const float inner_w = (std::max)(180.0f, card_w - 26.0f);
    const bool primary_is_portrait = (primary_aspect_raw < 1.0f);
    const float primary_aspect = primary_is_portrait
        ? std::clamp(primary_aspect_raw, 1.0f / 2.40f, 1.0f / 1.25f)
        : std::clamp(primary_aspect_raw, 1.25f, 2.40f);
    const float secondary_aspect = 1.0f / primary_aspect;

    out.btn_h = 30.0f;
    out.btn_w = std::clamp(desired_btn_w, 96.0f, (std::max)(112.0f, inner_w * 0.34f));

    const float gap_before_btn = 16.0f;
    const float sec_gap = has_secondary ? 10.0f : 0.0f;
    const float avail_preview_w = (std::max)(120.0f, inner_w - out.btn_w - gap_before_btn);
    const float max_h_cap = primary_is_portrait ? 164.0f : 154.0f;
    const float desired_h = primary_is_portrait
        ? std::clamp(132.0f + (card_w - 480.0f) * 0.08f, 126.0f, max_h_cap)
        : std::clamp(114.0f + (card_w - 480.0f) * 0.10f, 110.0f, max_h_cap);
    const float total_aspect = has_secondary ? (primary_aspect + secondary_aspect) : primary_aspect;
    const float max_h_for_w = (avail_preview_w - sec_gap) / total_aspect;
    const float preview_h = std::round(std::clamp((std::min)(desired_h, max_h_for_w), 74.0f, max_h_cap));

    out.main_h = preview_h;
    out.main_w = std::round(preview_h * primary_aspect);
    out.main_x = card_left + 14.0f;
    out.main_y_rel = 12.0f;

    out.show_portrait = has_secondary;
    if (has_secondary) {
        out.port_h = preview_h;
        out.port_w = std::round(preview_h * secondary_aspect);
        out.port_x = out.main_x + out.main_w + sec_gap;
    }

    out.row_height_dip = preview_h + 24.0f;
    out.btn_x = card_right - 12.0f - out.btn_w;
    out.btn_y_rel = out.main_y_rel + out.main_h - out.btn_h;
    return out;
}

AboutHeroThumbSizeDip ComputeAboutHeroThumbSizeDip(
    const core::MonitorOrientationAspect& orient) noexcept {
    AboutHeroThumbSizeDip out{};
    if (orient.is_portrait) {
        out.row_h = 100.0f;
        out.thumb_h = 92.0f;
        out.thumb_w = std::clamp(std::round(out.thumb_h * orient.actual_aspect), 52.0f, 82.0f);
    } else {
        out.row_h = 72.0f;
        out.thumb_h = 63.0f;
        out.thumb_w = std::clamp(std::round(out.thumb_h * orient.actual_aspect), 72.0f, 128.0f);
    }
    return out;
}

void RecordPortraitHistoryEntry(std::vector<std::wstring>& history, const std::wstring& path) {
    if (path.empty()) {
        return;
    }
    std::vector<std::wstring> next;
    next.reserve(5);
    next.push_back(path);
    for (const auto& existing : history) {
        if (next.size() >= 5u) {
            break;
        }
        if (existing.empty() || ::_wcsicmp(existing.c_str(), path.c_str()) == 0) {
            continue;
        }
        next.push_back(existing);
    }
    history = std::move(next);
}

void StampSettingsWindowAumid(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }
    Microsoft::WRL::ComPtr<IPropertyStore> prop_store;
    if (SUCCEEDED(::SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&prop_store))) &&
        prop_store != nullptr) {
        PROPVARIANT pv{};
        if (SUCCEEDED(::InitPropVariantFromString(kSettingsAumid, &pv))) {
            (void)prop_store->SetValue(PKEY_AppUserModel_ID, pv);
            (void)prop_store->Commit();
            (void)::PropVariantClear(&pv);
        }
    }
}

// Creates a native Windows 11 Settings Fluent HICON at the requested size via
// IconExtractionPipeline (IShellItemImageFactory / ImmersiveControlPanel unplated asset).
HICON CreateNativeSettingsWindowIcon(int size_px) noexcept {
    if (size_px <= 0) {
        return nullptr;
    }

    shell_view::IconExtractionRequest req{};
    req.path_or_aumid = kSettingsAumid;
    req.target_size_px = static_cast<uint32_t>(size_px);
    req.is_uwp_aumid = false;
    req.allow_content_thumbnail = false;
    req.suppress_auto_overlays = true;

    auto bmp_res = shell_view::IconExtractionPipeline::ExtractIconCpuBitmapSync(req);
    if (bmp_res.IsError() || !bmp_res.Value().IsValid()) {
        return nullptr;
    }

    const core::CpuBitmapData& src = bmp_res.Value();
    const int w = static_cast<int>(src.width);
    const int h = static_cast<int>(src.height);
    if (w <= 0 || h <= 0 || src.stride < static_cast<uint32_t>(w) * 4u) {
        return nullptr;
    }

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = w;
    bi.bV5Height = -h; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    void* bits = nullptr;
    HDC hdc = ::GetDC(nullptr);
    HBITMAP hbm_color = ::CreateDIBSection(
        hdc, reinterpret_cast<const BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ::ReleaseDC(nullptr, hdc);
    if (hbm_color == nullptr || bits == nullptr) {
        return nullptr;
    }

    const uint8_t* src_bytes = src.PixelData();
    if (src_bytes == nullptr) {
        ::DeleteObject(hbm_color);
        return nullptr;
    }
    auto* dst_pixels = static_cast<uint32_t*>(bits);
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = src_bytes + static_cast<size_t>(y) * src.stride;
        for (int x = 0; x < w; ++x) {
            const uint8_t pb = row[x * 4 + 0];
            const uint8_t pg = row[x * 4 + 1];
            const uint8_t pr = row[x * 4 + 2];
            const uint8_t a = row[x * 4 + 3];
            uint8_t r8 = 0;
            uint8_t g8 = 0;
            uint8_t b8 = 0;
            if (a > 0) {
                // Convert premultiplied PBGRA to straight BGRA for CreateIconIndirect alpha DIB.
                const uint32_t half_a = a / 2u;
                r8 = static_cast<uint8_t>((std::min)(255u, (static_cast<uint32_t>(pr) * 255u + half_a) / a));
                g8 = static_cast<uint8_t>((std::min)(255u, (static_cast<uint32_t>(pg) * 255u + half_a) / a));
                b8 = static_cast<uint8_t>((std::min)(255u, (static_cast<uint32_t>(pb) * 255u + half_a) / a));
            }
            dst_pixels[y * w + x] =
                (static_cast<uint32_t>(a) << 24) |
                (static_cast<uint32_t>(r8) << 16) |
                (static_cast<uint32_t>(g8) << 8) |
                static_cast<uint32_t>(b8);
        }
    }

    HBITMAP hbm_mask = ::CreateBitmap(w, h, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hbm_mask;
    ii.hbmColor = hbm_color;
    HICON hicon = ::CreateIconIndirect(&ii);
    if (hbm_mask != nullptr) {
        ::DeleteObject(hbm_mask);
    }
    ::DeleteObject(hbm_color);
    return hicon;
}

bool EqualsIgnoreCaseAsciiLocal(std::string_view a, std::string_view b) noexcept {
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

std::wstring ExtractFolderLeafName(std::wstring_view path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.remove_suffix(1);
    }
    const size_t sep = path.find_last_of(L"\\/");
    if (sep != std::wstring_view::npos && sep + 1 < path.size()) {
        return std::wstring(path.substr(sep + 1));
    }
    return std::wstring(path);
}

std::wstring ResolveScanRootDisplayTitle(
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

std::optional<std::wstring> RunShellFileOrFolderDialog(
    HWND owner_hwnd,
    bool pick_folder,
    const std::wstring& title,
    const std::wstring& initial_path,
    bool images_only,
    std::wstring_view custom_filter_label,
    std::wstring_view custom_filter_spec) {
    Logger::ScopedSlowOpSuppress slow_op_suppress;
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
        if (!custom_filter_label.empty() && !custom_filter_spec.empty()) {
            const std::wstring custom_lbl(custom_filter_label);
            const std::wstring custom_spec(custom_filter_spec);
            const COMDLG_FILTERSPEC filters[2] = {
                {custom_lbl.c_str(), custom_spec.c_str()},
                {all_label.c_str(), L"*.*"},
            };
            (void)dlg->SetFileTypes(2, filters);
            (void)dlg->SetFileTypeIndex(1);
        } else if (images_only) {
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

uint8_t FloatChannelToByte(float c) noexcept {
    const int val = static_cast<int>(std::lround(std::clamp(c, 0.0f, 1.0f) * 255.0f));
    return static_cast<uint8_t>(std::clamp(val, 0, 255));
}

std::string FormatColorHex(ColorRgba color) {
    return std::format(
        "#{:02X}{:02X}{:02X}",
        static_cast<unsigned int>(FloatChannelToByte(color.r)),
        static_cast<unsigned int>(FloatChannelToByte(color.g)),
        static_cast<unsigned int>(FloatChannelToByte(color.b)));
}

std::wstring FormatColorHexW(ColorRgba color) {
    return std::format(
        L"#{:02X}{:02X}{:02X}",
        static_cast<unsigned int>(FloatChannelToByte(color.r)),
        static_cast<unsigned int>(FloatChannelToByte(color.g)),
        static_cast<unsigned int>(FloatChannelToByte(color.b)));
}

bool SameRgbBytes(ColorRgba a, ColorRgba b) noexcept {
    return FloatChannelToByte(a.r) == FloatChannelToByte(b.r) &&
           FloatChannelToByte(a.g) == FloatChannelToByte(b.g) &&
           FloatChannelToByte(a.b) == FloatChannelToByte(b.b);
}

HsvColor RgbToHsv(ColorRgba color) noexcept {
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

ColorRgba HsvToRgb(float h, float s, float v) noexcept {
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

std::optional<ColorRgba> ParseHexColorW(std::wstring_view raw) noexcept {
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

std::optional<uint8_t> ParseByteChannelW(std::wstring_view raw) noexcept {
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

const std::array<ColorRgba, kColorPickerPresetCount>& GetAccentColorPresets() noexcept {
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

const std::array<ColorRgba, kColorPickerPresetCount>& GetSolidWallpaperPresets() noexcept {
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

std::wstring_view FormatWallpaperFitLabel(core::WallpaperFitMode fit) noexcept {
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

const char* WallpaperFitModeToConfigString(core::WallpaperFitMode fit) noexcept {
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

std::wstring_view FormatOrientationLabel(uint32_t orientation) noexcept {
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

std::wstring FormatPowerPerformanceModeLabel(os::PowerPerformanceMode mode) {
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

std::wstring FormatTimeoutSecondsLabel(uint32_t seconds) {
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

std::wstring FormatEnergySaverThresholdLabel(uint32_t percent) {
    if (percent == 0u) {
        return std::wstring(TrZhEn(L"从不", L"Never"));
    }
    if (percent >= 100u) {
        return std::wstring(TrZhEn(L"始终", L"Always"));
    }
    return std::format(L"{}%", percent);
}

std::wstring_view FormatTouchpadSensitivityLabel(uint32_t level) noexcept {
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

std::wstring FormatTouchpadCursorSpeedLabel(uint32_t speed) {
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

std::wstring_view FormatTouchpadScrollDirectionLabel(bool reversed) noexcept {
    return reversed
        ? TrZhEn(L"向下移动向下滚动", L"Down motion scrolls down")
        : TrZhEn(L"向下移动向上滚动", L"Down motion scrolls up");
}

std::wstring FormatPrinterSubtitle(const os::PrinterEntry& printer) {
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

std::wstring_view FormatDoublePinyinSchemeLabel(uint32_t scheme) noexcept {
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

std::wstring FormatInputProfilesSummary(const os::InputSettingsSnapshot& snap) {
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

std::wstring FormatInputOverrideLabel(const os::InputSettingsSnapshot& snap) {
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

void LaunchHardwareTool(std::wstring target, std::wstring arguments) {
    os::LaunchRequest req{};
    req.target = std::move(target);
    req.arguments = std::move(arguments);
    req.kind = os::LaunchTargetKind::Win32App;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

std::filesystem::path ResolveDeployedUninstallScriptPath() {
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

std::wstring QueryDefaultScreenshotsDirDisplay() {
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

std::wstring QueryDefaultScreenRecordingsDirDisplay() {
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

std::wstring FormatClipboardLimitLabel(uint32_t max_items) {
    if (max_items == 0u) {
        return std::wstring(TrZhEn(L"无上限", L"Unlimited"));
    }
    return I18n::IsEnglish()
        ? std::format(L"{} items", max_items)
        : ZhUiStr(std::format(L"{} 条", max_items));
}

} // namespace settings_detail

using namespace settings_detail;

SettingsDialogWindow::SettingsDialogWindow() = default;

SettingsDialogWindow::~SettingsDialogWindow() noexcept {
    Shutdown();
}

bool SettingsDialogWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    alive_token_ = std::make_shared<AsyncLifetime>();
    if (ctx_.eventBus != nullptr) {
        wallpaper_thumb_sub_ = ctx_.eventBus->SubscribeScoped<events::DesktopWallpaperThumbUpdatedEvent>(
            [this](const events::DesktopWallpaperThumbUpdatedEvent&) {
                if (!is_visible_ || !IsValid() || !root_widget_) {
                    return;
                }
                if (active_tab_ == NavTab::About) {
                    EnsureAboutWallpaperPreviewLoaded();
                    root_widget_->RebuildRows();
                    root_widget_->Invalidate();
                    if (surface_.IsValid()) {
                        surface_.Invalidate();
                        widget_host_.RenderToSurface();
                    }
                } else if (active_tab_ == NavTab::Personalization) {
                    EnsurePersonalizationWallpapersLoaded(false);
                    root_widget_->Invalidate();
                    if (surface_.IsValid()) {
                        surface_.Invalidate();
                        widget_host_.RenderToSurface();
                    }
                }
            });

        privacy_usage_sub_ = ctx_.eventBus->SubscribeScoped<events::PrivacyUsageChangedEvent>(
            [this](const events::PrivacyUsageChangedEvent&) {
                if (ctx_.privacyService != nullptr) {
                    privacy_usage_ = ctx_.privacyService->GetUsageSnapshot();
                }
                if (is_visible_ && IsValid() && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security && root_widget_) {
                    root_widget_->RebuildRows();
                }
            });

        privacy_consent_sub_ = ctx_.eventBus->SubscribeScoped<events::PrivacyConsentChangedEvent>(
            [this](const events::PrivacyConsentChangedEvent&) {
                if (privacy_op_busy_) {
                    return;
                }
                if (is_visible_ && IsValid() && mode_ == DialogMode::FullSettings &&
                    active_tab_ == NavTab::Security) {
                    RefreshPrivacyConsentAsync();
                } else {
                    privacy_refreshed_at_ = {};
                }
            });
    }
    return true;
}

void SettingsDialogWindow::Shutdown() noexcept {
    if (has_pending_resolution_revert_) {
        RevertPendingResolutionChange();
    }

    os::OcrModelManager::Instance().SetProgressCallback({});
    wallpaper_thumb_sub_.Reset();
    privacy_usage_sub_.Reset();
    privacy_consent_sub_.Reset();

    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
        alive_token_.reset();
    }

    ++lifecycle_seq_;
    SetRadioFullModeHold(false);
    UpdateTabRegWatch(false);
    ClearWifiSecretModalState();
    wifi_connect_mode_ = WifiConnectMode::None;
    wifi_connect_ssid_.clear();
    wifi_connect_error_.clear();
    hotspot_editing_ = false;
    hotspot_validation_error_.clear();
    net_edit_mode_ = NetEditMode::None;
    net_edit_adapter_guid_.clear();
    net_edit_if_index_ = 0;
    net_edit_error_.clear();
    vpn_adding_ = false;
    vpn_add_error_.clear();
    is_visible_ = false;
    is_opening_ = false;
    is_dragging_window_ = false;
    browse_modal_open_ = false;
    SetActiveModal(OverlayModalKind::None);
    inline_toast_kind_ = InlineToastKind::None;
    inline_toast_message_.clear();
    ReleaseAboutWallpaperPreview(false);
    ReleasePersonalizationWallpaperPreviews(false);

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
        ::KillTimer(GetHwnd(), kInlineToastTimerId);
        ::KillTimer(GetHwnd(), kTabRegRefreshTimerId);
        ::KillTimer(GetHwnd(), kDeviceChangeRefreshTimerId);
        UnregisterPowerNotifications();
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
        Hide();
    }

    ClearCachedSnapshotsOnShutdown();
    ReleaseIdleWindowAndWidgets();
    DestroyWindowIcons();
}

void SettingsDialogWindow::SetActiveModal(OverlayModalKind kind) noexcept {
    active_modal_ = kind;
    if (root_widget_) {
        root_widget_->ResetModalFocus();
        if (SettingsRootWidget::IsConfirmModalKind(kind)) {
            root_widget_->RequestFocus();
        }
    }
}

void SettingsDialogWindow::ShowSettings(
    HMONITOR preferred_monitor,
    std::optional<NavTab> target_tab,
    ScrollTarget scroll_target,
    std::string anchor_key) {
    (void)OpenInternal(
        DialogMode::FullSettings,
        preferred_monitor,
        target_tab,
        scroll_target,
        std::move(anchor_key));
}

void SettingsDialogWindow::ShowUninstallConfirm(HMONITOR preferred_monitor) {
    if (is_visible_ && IsValid() && mode_ == DialogMode::FullSettings) {
        if (has_pending_resolution_revert_) {
            RevertPendingResolutionChange();
        }
        keep_user_config_ = false;
        SetActiveModal(OverlayModalKind::UninstallConfirm);
        if (root_widget_) {
            root_widget_->SetColorPickerInputsVisible(false);
            root_widget_->ArrangeHotspotEditInputs();
            root_widget_->RequestFocus();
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
    const bool is_minimized = IsValid() && (::IsIconic(GetHwnd()) != FALSE);
    if (is_visible_ && !is_minimized && mode_ == DialogMode::FullSettings &&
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
    ScrollTarget scroll_target,
    std::string anchor_key) {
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

    if (target_tab.has_value() && *target_tab == NavTab::Launcher) {
        target_tab = NavTab::LiteShell;
    }

    const bool was_visible = is_visible_;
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
    if (active_tab_ == NavTab::Launcher) {
        active_tab_ = NavTab::LiteShell;
    }
    if (mode_ == DialogMode::StandaloneUninstall) {
        keep_user_config_ = false;
        SetActiveModal(OverlayModalKind::None);
        if (root_widget_) {
            root_widget_->SetColorPickerInputsVisible(false);
        }
    } else if (mode_changed || tab_changed ||
               (has_target_tab && active_modal_ != OverlayModalKind::None &&
                active_modal_ != OverlayModalKind::ResolutionRevertConfirm)) {
        SetActiveModal(OverlayModalKind::None);
        if (root_widget_) {
            root_widget_->SetColorPickerInputsVisible(false);
            if (mode_changed || tab_changed) {
                if (wifi_connect_mode_ != WifiConnectMode::None) {
                    root_widget_->ExitWifiConnectMode(false);
                }
                if (hotspot_editing_) {
                    root_widget_->ExitHotspotEditMode(false);
                }
                if (net_edit_mode_ != NetEditMode::None && !net_edit_busy_) {
                    root_widget_->ExitNetIpDnsEditMode(false);
                }
                if (vpn_adding_ && !vpn_create_busy_) {
                    root_widget_->ExitVpnAddMode(false);
                }
            }
        }
    }

    if (mode_changed || !was_visible) {
        user_dragged_position_ = false;
    }

    const bool desired_resizable = (mode_ == DialogMode::FullSettings);
    if (IsValid() && window_is_resizable_mode_ != desired_resizable) {
        UpdateTabRegWatch(false);
        UnregisterPowerNotifications();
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
        surface_.Shutdown();
        Destroy();
        backdrop_active_ = false;
        is_window_maximized_ = false;
        tracking_nc_mouse_leave_ = false;
        nc_max_btn_pressed_ = false;
    }

    active_monitor_ = ResolveTargetMonitor(preferred_monitor);
    uint32_t target_dpi = kDefaultSystemDpi;
    const RectI centered_bounds = ComputeCenteredBounds(active_monitor_, mode_, target_dpi);

    if (!EnsureWindowAndSurface(centered_bounds, target_dpi)) {
        is_opening_ = false;
        return false;
    }

    if (mode_ == DialogMode::FullSettings) {
        // Re-ensure power notifications are registered even when reopening before idle teardown.
        RegisterPowerNotifications();
        RefreshActiveTabOnEnter(active_tab_, !was_visible);
        SetRadioFullModeHold(active_tab_ == NavTab::Network);
        UpdateTabRegWatch(true);
    } else {
        UnregisterPowerNotifications();
        SetRadioFullModeHold(false);
        UpdateTabRegWatch(false);
    }

    if (!was_visible || mode_changed) {
        ApplyWindowGeometryForCurrentState();
    }

    const wchar_t* win_title = (mode_ == DialogMode::StandaloneUninstall)
        ? TrZhEnC(L"卸载 LiteShell", L"Uninstall LiteShell")
        : TrZhEnC(L"设置", L"Settings");
    ::SetWindowTextW(GetHwnd(), win_title);

    auto zero_redirection_surface = [hwnd = GetHwnd()]() noexcept {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            return;
        }
        if ((::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0) {
            return;
        }
        if (HDC hdc = ::GetDC(hwnd); hdc != nullptr) {
            RECT rc{};
            if (::GetClientRect(hwnd, &rc)) {
                ::PatBlt(hdc, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, BLACKNESS);
            }
            ::ReleaseDC(hwnd, hdc);
        }
    };

    auto apply_initial_scroll = [&]() noexcept {
        if (!root_widget_) {
            return;
        }
        if (!anchor_key.empty()) {
            root_widget_->NavigateToAnchorKey(anchor_key);
            return;
        }
        if (scroll_target == ScrollTarget::None) {
            return;
        }
        switch (scroll_target) {
            case ScrollTarget::Updates:
                root_widget_->ScrollToUpdatesSection();
                break;
            case ScrollTarget::Notifications:
                root_widget_->ScrollToNotificationsSection();
                break;
            case ScrollTarget::Bottom:
                if (active_tab_ == NavTab::LiteShell) {
                    root_widget_->ScrollToUpdatesSection();
                } else {
                    root_widget_->ScrollToBottom();
                }
                break;
            case ScrollTarget::None:
            default:
                break;
        }
    };

    is_visible_ = true;
    if (mode_ == DialogMode::FullSettings) {
        const bool opening_maximized = (!was_visible || mode_changed) && saved_maximized_;
        if (opening_maximized) {
            (void)SetCloaked(true);
            Show(SW_MAXIMIZE);
            SetZOrder(HWND_NOTOPMOST);
            is_window_maximized_ = (::IsZoomed(GetHwnd()) != FALSE);
            const SizeI client_px = GetClientSizePx();
            if (surface_.IsValid() && client_px.width > 0 && client_px.height > 0) {
                surface_.Resize(client_px.width, client_px.height, GetDpi());
                widget_host_.SetDpi(GetDpi());
                widget_host_.UpdateLayout(surface_.GetSizeDip());
            }
            if (root_widget_) {
                root_widget_->SetWindowMaximizedState(is_window_maximized_);
                root_widget_->SetMaximizeButtonNcState(false, false);
                if (mode_changed || tab_changed) {
                    root_widget_->ResetScroll();
                }
                root_widget_->RebuildRows();
                apply_initial_scroll();
            }
            zero_redirection_surface();
            surface_.Invalidate();
            widget_host_.RenderToSurface();
            (void)SetCloaked(false);
        } else {
            is_window_maximized_ = (was_visible && !mode_changed && ::IsZoomed(GetHwnd()) != FALSE);
            const SizeI client_px = GetClientSizePx();
            if (surface_.IsValid() && client_px.width > 0 && client_px.height > 0) {
                surface_.Resize(client_px.width, client_px.height, GetDpi());
                widget_host_.SetDpi(GetDpi());
                widget_host_.UpdateLayout(surface_.GetSizeDip());
            }
            if (root_widget_) {
                root_widget_->SetWindowMaximizedState(is_window_maximized_);
                root_widget_->SetMaximizeButtonNcState(false, false);
                if (mode_changed || tab_changed) {
                    root_widget_->ResetScroll();
                }
                root_widget_->RebuildRows();
                apply_initial_scroll();
            }
            zero_redirection_surface();
            surface_.Invalidate();
            widget_host_.RenderToSurface();

            const bool was_iconic = (::IsIconic(GetHwnd()) != FALSE);
            if (was_iconic) {
                Show(SW_RESTORE);
            } else {
                Show(SW_SHOW);
            }
            SetZOrder(HWND_NOTOPMOST);
            is_window_maximized_ = (::IsZoomed(GetHwnd()) != FALSE);
            if (was_iconic && (scroll_target != ScrollTarget::None || !anchor_key.empty()) && root_widget_) {
                apply_initial_scroll();
                surface_.Invalidate();
                widget_host_.RenderToSurface();
            }
        }
    } else {
        is_window_maximized_ = false;
        if (root_widget_) {
            root_widget_->SetWindowMaximizedState(false);
            root_widget_->SetMaximizeButtonNcState(false, false);
            if (mode_changed || tab_changed) {
                root_widget_->ResetScroll();
            }
            root_widget_->ResetModalFocus();
            root_widget_->RebuildRows();
            root_widget_->RequestFocus();
        }
        zero_redirection_surface();
        surface_.Invalidate();
        widget_host_.RenderToSurface();
        Show(::IsIconic(GetHwnd()) ? SW_RESTORE : SW_SHOW);
        SetZOrder(HWND_TOPMOST);
    }

    (void)ForceActivateWindow(GetHwnd());
    ::SetFocus(GetHwnd());
    ::InvalidateRect(GetHwnd(), nullptr, TRUE);

    is_opening_ = false;

    if (mode_ == DialogMode::FullSettings) {
        PrewarmSettingsStatesAsync(active_tab_);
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

    if (mode_ == DialogMode::FullSettings && IsValid()) {
        SaveCurrentWindowGeometry();
    }

    is_visible_ = false;
    is_opening_ = false;
    SetRadioFullModeHold(false);
    UpdateTabRegWatch(false);
    ClearWifiSecretModalState();
    if (root_widget_) {
        root_widget_->ExitWifiConnectMode(false);
        root_widget_->ExitHotspotEditMode(false);
        root_widget_->ExitNetIpDnsEditMode(false);
        root_widget_->ExitVpnAddMode(false);
        root_widget_->SetColorPickerInputsVisible(false);
        root_widget_->ArrangeHotspotEditInputs();
    } else {
        wifi_connect_mode_ = WifiConnectMode::None;
        wifi_connect_ssid_.clear();
        wifi_connect_error_.clear();
        hotspot_editing_ = false;
        hotspot_validation_error_.clear();
        net_edit_mode_ = NetEditMode::None;
        net_edit_adapter_guid_.clear();
        net_edit_if_index_ = 0;
        net_edit_error_.clear();
        vpn_adding_ = false;
        vpn_add_error_.clear();
    }
    is_window_maximized_ = false;
    tracking_nc_mouse_leave_ = false;
    nc_max_btn_pressed_ = false;
    SetActiveModal(OverlayModalKind::None);
    inline_toast_kind_ = InlineToastKind::None;
    inline_toast_message_.clear();
    ReleaseAboutWallpaperPreview(false);
    ReleasePersonalizationWallpaperPreviews(false);
    user_dragged_position_ = false;
    defender_prefs_draft_dirty_ = false;
    wu_policy_draft_dirty_ = false;

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kResolutionRevertTimerId);
        ::KillTimer(GetHwnd(), kInlineToastTimerId);
        ::KillTimer(GetHwnd(), kTabRegRefreshTimerId);
        ::KillTimer(GetHwnd(), kDeviceChangeRefreshTimerId);
        UnregisterPowerNotifications();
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
        const bool resizable = (mode_ == DialogMode::FullSettings);
        os::WindowCreateParams params{};
        params.class_name = resizable ? kSettingsWindowClass : kUninstallDialogWindowClass;
        params.window_name = resizable
            ? TrZhEnC(L"设置", L"Settings")
            : TrZhEnC(L"卸载 LiteShell", L"Uninstall LiteShell");
        if (resizable) {
            params.style =
                (WS_OVERLAPPEDWINDOW & ~WS_SYSMENU) | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
            params.ex_style = WS_EX_APPWINDOW;
        } else {
            params.style = WS_POPUP;
            params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        }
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
        window_is_resizable_mode_ = resizable;
        RegisterPowerNotifications();

        if (resizable) {
            HWND hwnd = GetHwnd();
            StampSettingsWindowAumid(hwnd);
            if (window_icon_big_ != nullptr) {
                (void)::SendMessageW(
                    hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(window_icon_big_));
            }
            if (window_icon_small_ != nullptr) {
                (void)::SendMessageW(
                    hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(window_icon_small_));
            }
            if (window_icon_big_ == nullptr && window_icon_small_ == nullptr && !window_icons_loading_) {
                if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
                    window_icons_loading_ = true;
                    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
                    auto* bus = ctx_.eventBus;
                    ctx_.threadPool->SubmitMta([this, weak_alive, bus]() {
                        HICON big_ic = CreateNativeSettingsWindowIcon(48);
                        HICON small_ic = CreateNativeSettingsWindowIcon(24);
                        bus->PostCallbackToMainThread([this, weak_alive, big_ic, small_ic]() noexcept {
                            auto guard = weak_alive.lock();
                            if (!guard || !guard->alive.load(std::memory_order_acquire)) {
                                if (big_ic != nullptr) ::DestroyIcon(big_ic);
                                if (small_ic != nullptr) ::DestroyIcon(small_ic);
                                return;
                            }
                            window_icons_loading_ = false;
                            if (window_icon_big_ == nullptr) {
                                window_icon_big_ = big_ic;
                            } else if (big_ic != nullptr) {
                                ::DestroyIcon(big_ic);
                            }
                            if (window_icon_small_ == nullptr) {
                                window_icon_small_ = small_ic;
                            } else if (small_ic != nullptr) {
                                ::DestroyIcon(small_ic);
                            }
                            if (IsValid() && window_is_resizable_mode_) {
                                if (window_icon_big_ != nullptr) {
                                    (void)::SendMessageW(
                                        GetHwnd(), WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(window_icon_big_));
                                }
                                if (window_icon_small_ != nullptr) {
                                    (void)::SendMessageW(
                                        GetHwnd(), WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(window_icon_small_));
                                }
                            }
                        });
                    });
                } else {
                    window_icon_big_ = CreateNativeSettingsWindowIcon(48);
                    window_icon_small_ = CreateNativeSettingsWindowIcon(24);
                    if (window_icon_big_ != nullptr) {
                        (void)::SendMessageW(
                            hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(window_icon_big_));
                    }
                    if (window_icon_small_ != nullptr) {
                        (void)::SendMessageW(
                            hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(window_icon_small_));
                    }
                }
            }

            const BOOL disable_dwm_transitions = TRUE;
            (void)::DwmSetWindowAttribute(
                hwnd,
                DWMWA_TRANSITIONS_FORCEDISABLED,
                &disable_dwm_transitions,
                sizeof(disable_dwm_transitions));

            const DWORD wtnca_flags =
                WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON | WTNCA_NOSYSMENU | WTNCA_NOMIRRORHELP;
            (void)::SetWindowThemeNonClientAttributes(hwnd, wtnca_flags, WTNCA_VALIDBITS);

            const MARGINS dwm_margins{0, 0, 0, 1};
            (void)::DwmExtendFrameIntoClientArea(hwnd, &dwm_margins);

            ::SetWindowPos(
                hwnd,
                nullptr,
                0,
                0,
                0,
                0,
                SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        (void)SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (!surface_.IsValid()) {
        const SizeI client_px = GetClientSizePx();
        const uint32_t surf_dpi = (initial_dpi > 0) ? initial_dpi : GetDpi();
        surface_.SetDirtyRectEnabled(mode_ == DialogMode::FullSettings);
        if (!surface_.Initialize(
                ctx_.renderEngine,
                GetHwnd(),
                (std::max)(1, client_px.width),
                (std::max)(1, client_px.height),
                surf_dpi)) {
            UnregisterPowerNotifications();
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
    widget_host_.SetInvalidateCallback([this](const RectF& dirty_dip) {
        if (IsValid() && is_visible_) {
            if (!dirty_dip.IsEmpty() && surface_.IsValid()) {
                const float scale = surface_.GetScaleFactor();
                const RECT rc_px{
                    static_cast<LONG>(std::floor(dirty_dip.left * scale)),
                    static_cast<LONG>(std::floor(dirty_dip.top * scale)),
                    static_cast<LONG>(std::ceil(dirty_dip.right * scale)),
                    static_cast<LONG>(std::ceil(dirty_dip.bottom * scale)),
                };
                ::InvalidateRect(GetHwnd(), &rc_px, FALSE);
            } else {
                ::InvalidateRect(GetHwnd(), nullptr, FALSE);
            }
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

    // Stop any in-flight background prewarm/scans and release heavy UI/GPU resources (HWND,
    // SwapChain, D2D bitmaps, wallpaper pixel buffers, widget rows, transient edit/catalog lists).
    // Lightweight prewarmed OS state snapshots (~20-30 KB, zero handles/VRAM) are intentionally
    // preserved across close/reopen so reopening & tab switching never stall on OS queries;
    // ClearCachedSnapshotsOnShutdown() frees them completely at process exit.
    ++prewarm_seq_;
    prewarm_in_flight_ = false;
    printers_loading_ = false;
    ++printers_query_seq_;
    recording_gpus_loading_ = false;
    ++recording_gpus_seq_;
    lock_screen_loading_ = false;
    ++lock_screen_query_seq_;
    display_power_loading_ = false;
    ++display_power_query_seq_;
    hardware_loading_ = false;
    ++hardware_query_seq_;
    time_input_loading_ = false;
    ++time_input_query_seq_;
    proxy_loading_ = false;
    ++proxy_query_seq_;
    device_about_loading_ = false;
    ++device_about_query_seq_;
    input_catalog_.clear();
    input_catalog_.shrink_to_fit();
    input_catalog_loaded_ = false;
    lock_screen_policy_busy_ = false;
    ReleaseAboutWallpaperPreview(false);
    ReleasePersonalizationWallpaperPreviews(false);
    activation_loading_ = false;
    product_key_installing_ = false;
    ++activation_query_seq_;
    SetRadioFullModeHold(false);
    UpdateTabRegWatch(false);
    ++shell_ext_scan_seq_;
    shell_ext_scanning_ = false;
    ClearWifiSecretModalState();
    wifi_networks_expanded_ = false;
    wifi_networks_show_all_ = false;
    wifi_connect_mode_ = WifiConnectMode::None;
    wifi_connect_ssid_.clear();
    wifi_connect_error_.clear();
    hotspot_editing_ = false;
    hotspot_validation_error_.clear();
    expanded_adapter_guid_.clear();
    expanded_adapter_details_ = {};
    ++adapter_details_seq_;
    adapter_details_inflight_guid_.clear();
    adapter_details_queried_guid_.clear();
    net_category_busy_ = false;
    net_edit_mode_ = NetEditMode::None;
    net_edit_adapter_guid_.clear();
    net_edit_if_index_ = 0;
    net_edit_busy_ = false;
    net_edit_error_.clear();
    ++vpn_query_seq_;
    vpn_adding_ = false;
    vpn_create_busy_ = false;
    vpn_props_busy_ = false;
    vpn_add_error_.clear();
    vpn_busy_name_.clear();
    vpn_pending_delete_name_.clear();
    vpn_pending_delete_pbk_.clear();
    net_reset_busy_ = false;
    adapter_busy_alias_.clear();
    adapter_busy_alias_.shrink_to_fit();
    bt_confirm_unpair_id_.clear();
    bt_confirm_unpair_id_.shrink_to_fit();
    bt_expanded_device_id_.clear();
    bt_expanded_device_id_.shrink_to_fit();
    wifi_known_expanded_ = false;
    prompt_modal_error_.clear();
    prompt_modal_error_.shrink_to_fit();

    defender_admin_ = {};
    defender_status_loading_ = false;
    defender_admin_loading_ = false;
    defender_prefs_draft_dirty_ = false;
    defender_busy_label_.clear();
    defender_busy_label_.shrink_to_fit();
    ++defender_status_seq_;

    privacy_consent_loading_ = false;
    ++privacy_consent_seq_;

    if (wu_cancel_token_) {
        wu_cancel_token_->store(true, std::memory_order_release);
        wu_cancel_token_.reset();
    }
    wu_policy_draft_dirty_ = false;
    wu_loading_ = false;
    wu_scanning_online_ = false;
    wu_busy_label_.clear();
    wu_busy_label_.shrink_to_fit();
    wu_pending_uninstall_item_ = {};
    ++wu_query_seq_;

    if (storage_scan_cancel_token_) {
        storage_scan_cancel_token_->store(true, std::memory_order_release);
        storage_scan_cancel_token_.reset();
    }
    hags_busy_ = false;
    console_lock_busy_ = false;
    storage_overview_loading_ = false;
    ++storage_overview_seq_;
    storage_decrypt_busy_letter_ = 0;
    temp_cleanup_expanded_ = false;
    temp_cleanup_scanning_ = false;
    temp_cleanup_cleaning_ = false;
    ++temp_cleanup_seq_;
    temp_cleanup_scan_ = {};
    temp_cleanup_selected_.clear();
    temp_cleanup_selected_.shrink_to_fit();

    update_snapshot_ = {};
    ocr_download_snapshot_ = {};
    os::OcrModelManager::Instance().SetProgressCallback({});

    surface_.Shutdown();
    UnregisterPowerNotifications();
    Destroy();
    backdrop_active_ = false;

    if (ctx_.brushFontCache != nullptr) {
        ctx_.brushFontCache->ClearTextLayoutCache();
    }

    if (used_shell_file_dialog_) {
        used_shell_file_dialog_ = false;
        ::CoFreeUnusedLibrariesEx(0, 0);
        ::CoFreeUnusedLibrariesEx(0, 0);
    }

    if (ctx_.renderEngine != nullptr) {
        ctx_.renderEngine->TrimDxgiDevice();
    }
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestIdleMemoryTrimEvent{});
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

void SettingsDialogWindow::ClearCachedSnapshotsOnShutdown() noexcept {
    displays_.clear();
    displays_.shrink_to_fit();
    displays_loaded_ = false;
    touchpad_snapshot_ = {};
    mouse_snapshot_ = {};
    mouse_snapshot_loaded_ = false;
    accessibility_snapshot_ = {};
    kbd_mouse_extras_ = {};
    accessibility_loaded_ = false;
    hardware_loaded_ = false;
    printers_snapshot_ = {};
    printers_loaded_ = false;
    power_snapshot_ = {};
    graphics_snapshot_ = {};
    graphics_loaded_ = false;
    storage_overview_ = {};
    storage_overview_loaded_ = false;
    storage_sense_ = {};
    storage_sense_loaded_ = false;
    system_power_snapshots_loaded_ = false;
    input_catalog_.clear();
    input_catalog_.shrink_to_fit();
    input_catalog_loaded_ = false;
    input_snapshot_ = {};
    input_snapshot_loaded_ = false;
    datetime_snapshot_ = {};
    datetime_loaded_ = false;
    lock_screen_info_ = {};
    lock_screen_loaded_ = false;
    proxy_snapshot_ = {};
    proxy_loaded_ = false;
    device_about_ = {};
    device_about_loaded_ = false;
    activation_snapshot_ = {};
    radio_snapshot_ = {};
    radio_snapshot_loaded_ = false;
    bluetooth_snapshot_ = {};
    bluetooth_snapshot_loaded_ = false;
    vpn_entries_.clear();
    vpn_entries_.shrink_to_fit();
    vpn_loaded_ = false;
    defender_status_ = {};
    defender_admin_ = {};
    defender_status_loaded_ = false;
    defender_prefs_draft_ = {};
    privacy_consent_ = {};
    privacy_usage_ = {};
    privacy_consent_loaded_ = false;
    privacy_refreshed_at_ = {};
    wu_policy_ = {};
    wu_policy_draft_ = {};
    wu_catalog_ = {};
    wu_uninstallable_.clear();
    wu_uninstallable_.shrink_to_fit();
    wu_selected_ids_.clear();
    wu_selected_ids_.shrink_to_fit();
    wu_loaded_ = false;
    recording_gpu_adapters_.clear();
    recording_gpu_adapters_.shrink_to_fit();
    recording_gpus_loaded_ = false;
    displays_refreshed_at_ = {};
    system_power_refreshed_at_ = {};
    hardware_refreshed_at_ = {};
    lock_screen_refreshed_at_ = {};
    datetime_refreshed_at_ = {};
    input_refreshed_at_ = {};
    proxy_refreshed_at_ = {};
    device_about_refreshed_at_ = {};
    recording_gpus_refreshed_at_ = {};
    storage_overview_refreshed_at_ = {};
    printers_refreshed_at_ = {};
    vpn_refreshed_at_ = {};
    defender_refreshed_at_ = {};
    wu_refreshed_at_ = {};
    if (used_winrt_apis_) {
        used_winrt_apis_ = false;
        winrt::clear_factory_cache();
    }
}

void SettingsDialogWindow::TrimResources() {
    if (is_visible_ || is_opening_ || browse_modal_open_) {
        return;
    }

    widget_host_.SuspendAnimationTimer();
    ++prewarm_seq_;
    prewarm_in_flight_ = false;
    input_catalog_.clear();
    input_catalog_.shrink_to_fit();
    input_catalog_loaded_ = false;
    ReleaseAboutWallpaperPreview(false);
    ReleasePersonalizationWallpaperPreviews(false);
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
        : TrZhEnC(L"设置", L"Settings");
    wchar_t cur_title[128]{};
    ::GetWindowTextW(GetHwnd(), cur_title, static_cast<int>(std::size(cur_title)));
    if (std::wstring_view(cur_title) != std::wstring_view(win_title)) {
        ::SetWindowTextW(GetHwnd(), win_title);
    }

    if (root_widget_) {
        if (active_tab_ == NavTab::About) {
            EnsureAboutWallpaperPreviewLoaded();
        } else if (active_tab_ == NavTab::Personalization) {
            EnsurePersonalizationWallpapersLoaded(false);
            EnsurePersonalizationLockScreenLoaded(false);
        }
        root_widget_->RebuildRows();
    }
    if (surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void SettingsDialogWindow::RefreshThemeAndMaterial(bool reapply_material) {
    if (!IsValid()) {
        return;
    }

    HWND hwnd = GetHwnd();
    if (reapply_material) {
        const DWORD wtnca_flags =
            WTNCA_NODRAWCAPTION | WTNCA_NODRAWICON | WTNCA_NOSYSMENU | WTNCA_NOMIRRORHELP;
        if (window_is_resizable_mode_) {
            (void)::SetWindowThemeNonClientAttributes(hwnd, wtnca_flags, WTNCA_VALIDBITS);
        }

        if (ctx_.themeManager != nullptr) {
            const auto theme = ctx_.themeManager->GetResolvedTheme();
            corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
            backdrop_active_ =
                ctx_.themeManager->ApplyWindowMaterial(hwnd, core::ShellSurfaceKind::Flyout, true);
        } else {
            (void)SetCornerPreference(os::WindowCornerMode::Round);
        }

        if (window_is_resizable_mode_) {
            (void)::SetWindowThemeNonClientAttributes(hwnd, wtnca_flags, WTNCA_VALIDBITS);
        }

        if ((::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) == 0) {
            if (HDC hdc = ::GetDC(hwnd); hdc != nullptr) {
                RECT rc{};
                if (::GetClientRect(hwnd, &rc)) {
                    ::PatBlt(hdc, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, BLACKNESS);
                }
                ::ReleaseDC(hwnd, hdc);
            }
        }
    }

    last_known_power_saver_active_ = os::PowerAndSession::IsEffectivePowerSaverActive();

    if (is_visible_ && root_widget_) {
        if (active_tab_ == NavTab::About) {
            EnsureAboutWallpaperPreviewLoaded();
        } else if (active_tab_ == NavTab::Personalization) {
            EnsurePersonalizationWallpapersLoaded(true);
            EnsurePersonalizationLockScreenLoaded(false);
        }
        root_widget_->RebuildRows();
    }
    if (is_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
        if (reapply_material) {
            ::InvalidateRect(hwnd, nullptr, TRUE);
        }
    }
}

void SettingsDialogWindow::RegisterPowerNotifications() noexcept {
    UnregisterPowerNotifications();
    if (!IsValid() || mode_ != DialogMode::FullSettings) {
        return;
    }
    static constexpr GUID kGuidActivePowerScheme = {
        0x31F9F286u, 0x5084u, 0x42FEu, {0xB7u, 0x20u, 0x2Bu, 0x02u, 0x64u, 0x99u, 0x37u, 0x63u}
    };
    HWND hwnd = GetHwnd();
    power_scheme_notify_ = ::RegisterPowerSettingNotification(
        hwnd, &kGuidActivePowerScheme, DEVICE_NOTIFY_WINDOW_HANDLE);
    power_personality_notify_ = ::RegisterPowerSettingNotification(
        hwnd, &GUID_POWERSCHEME_PERSONALITY, DEVICE_NOTIFY_WINDOW_HANDLE);
    power_saving_notify_ = ::RegisterPowerSettingNotification(
        hwnd, &GUID_POWER_SAVING_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);
}

void SettingsDialogWindow::UnregisterPowerNotifications() noexcept {
    if (power_scheme_notify_ != nullptr) {
        (void)::UnregisterPowerSettingNotification(power_scheme_notify_);
        power_scheme_notify_ = nullptr;
    }
    if (power_personality_notify_ != nullptr) {
        (void)::UnregisterPowerSettingNotification(power_personality_notify_);
        power_personality_notify_ = nullptr;
    }
    if (power_saving_notify_ != nullptr) {
        (void)::UnregisterPowerSettingNotification(power_saving_notify_);
        power_saving_notify_ = nullptr;
    }
}

void SettingsDialogWindow::OnDoNotDisturbStateChanged() {
    if (!is_visible_ || mode_ != DialogMode::FullSettings || !root_widget_) {
        return;
    }
    if (active_tab_ == NavTab::TaskbarAndPanels) {
        root_widget_->RebuildRows();
    }
}

bool SettingsDialogWindow::GetEffectiveDoNotDisturb() const {
    if (get_effective_dnd_cb_) {
        return get_effective_dnd_cb_();
    }
    if (ctx_.configCenter != nullptr) {
        return ctx_.configCenter->GetConfig().flyouts.notification_do_not_disturb;
    }
    return false;
}

void SettingsDialogWindow::SetEffectiveDoNotDisturb(bool enabled) {
    if (set_effective_dnd_cb_) {
        set_effective_dnd_cb_(enabled);
        return;
    }
    if (ctx_.configCenter != nullptr) {
        auto cfg = ctx_.configCenter->GetConfig();
        cfg.flyouts.notification_do_not_disturb = enabled;
        (void)ctx_.configCenter->SaveConfig(cfg, true);
    }
}

void SettingsDialogWindow::SetDoNotDisturbScheduleEnabled(bool enabled) {
    if (set_dnd_schedule_enabled_cb_) {
        set_dnd_schedule_enabled_cb_(enabled);
        return;
    }
    if (ctx_.configCenter != nullptr) {
        auto cfg = ctx_.configCenter->GetConfig();
        cfg.flyouts.notification_dnd_schedule_enabled = enabled;
        (void)ctx_.configCenter->SaveConfig(cfg, true);
    }
}

void SettingsDialogWindow::OnPowerSaverStateMaybeChanged() {
    const bool now_saver = os::PowerAndSession::IsEffectivePowerSaverActive();
    const bool saver_changed = (now_saver != last_known_power_saver_active_);
    last_known_power_saver_active_ = now_saver;
    if (saver_changed) {
        system_power_refreshed_at_ = {};
    }
    if (!is_visible_ || mode_ != DialogMode::FullSettings || !root_widget_) {
        return;
    }
    if (active_tab_ == NavTab::Display) {
        const os::PowerSettingsSnapshot next_pwr = os::QueryPowerSettings();
        const bool power_changed =
            next_pwr.mode != power_snapshot_.mode ||
            next_pwr.ac_mode != power_snapshot_.ac_mode ||
            next_pwr.dc_mode != power_snapshot_.dc_mode ||
            next_pwr.active_scheme_is_balanced != power_snapshot_.active_scheme_is_balanced ||
            next_pwr.active_scheme_name != power_snapshot_.active_scheme_name ||
            next_pwr.ac_screen_timeout_sec != power_snapshot_.ac_screen_timeout_sec ||
            next_pwr.dc_screen_timeout_sec != power_snapshot_.dc_screen_timeout_sec ||
            next_pwr.ac_sleep_timeout_sec != power_snapshot_.ac_sleep_timeout_sec ||
            next_pwr.dc_sleep_timeout_sec != power_snapshot_.dc_sleep_timeout_sec ||
            next_pwr.energy_saver_threshold_percent != power_snapshot_.energy_saver_threshold_percent ||
            next_pwr.ac_power_button_action != power_snapshot_.ac_power_button_action ||
            next_pwr.dc_power_button_action != power_snapshot_.dc_power_button_action ||
            next_pwr.ac_lid_close_action != power_snapshot_.ac_lid_close_action ||
            next_pwr.dc_lid_close_action != power_snapshot_.dc_lid_close_action ||
            next_pwr.ac_console_lock != power_snapshot_.ac_console_lock ||
            next_pwr.dc_console_lock != power_snapshot_.dc_console_lock;
        if (saver_changed || power_changed) {
            power_snapshot_ = next_pwr;
            system_power_snapshots_loaded_ = true;
            system_power_refreshed_at_ = std::chrono::steady_clock::now();
            root_widget_->RebuildRows();
        }
    } else if (saver_changed && active_tab_ == NavTab::Personalization) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::OnAudioStateChanged(const os::AudioEndpointSnapshot& snapshot) {
    const bool changed = !has_last_known_mic_muted_ || (last_known_mic_muted_ != snapshot.is_mic_muted);
    last_known_mic_muted_ = snapshot.is_mic_muted;
    has_last_known_mic_muted_ = true;
    if (changed && is_visible_ && mode_ == DialogMode::FullSettings &&
        active_tab_ == NavTab::Security && root_widget_) {
        root_widget_->RebuildRows();
    }
}

void SettingsDialogWindow::OnDeviceLostRecovered() {
    if (!surface_.IsValid()) {
        return;
    }
    if (root_widget_) {
        root_widget_->ReleaseCornerSpriteCache();
    }
    ReleaseAboutWallpaperPreview(true);
    ReleasePersonalizationWallpaperPreviews(true);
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
    displays_refreshed_at_ = {};
    recording_gpus_refreshed_at_ = {};
    recording_gpus_loading_ = false;
    ++recording_gpus_seq_;
    if (!is_visible_ || !IsValid()) {
        return;
    }
    if (mode_ == DialogMode::FullSettings && active_tab_ == NavTab::Personalization) {
        pers_wp_state_key_.clear();
        pers_lock_state_key_.clear();
        EnsurePersonalizationWallpapersLoaded(true);
        EnsurePersonalizationLockScreenLoaded(true);
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    } else if (mode_ == DialogMode::FullSettings && active_tab_ == NavTab::About) {
        about_wp_key_.clear();
        about_wp_snap_gen_ = 0;
        EnsureAboutWallpaperPreviewLoaded();
        if (root_widget_) {
            root_widget_->RebuildRows();
        }
    } else if (mode_ == DialogMode::FullSettings && active_tab_ == NavTab::Display) {
        RefreshDisplayAndPowerAsync(true);
    } else if (mode_ == DialogMode::FullSettings && active_tab_ == NavTab::LiteShell) {
        RefreshRecordingGpusAsync();
    }
    RepositionOnActiveMonitor();
}

void CALLBACK SettingsDialogWindow::OnTabRegChanged(
    PVOID context,
    BOOLEAN /*timer_or_wait_fired*/) noexcept {
    auto* slot = static_cast<TabRegWatchSlot*>(context);
    if (slot == nullptr) {
        return;
    }
    if (slot->event != nullptr && slot->key != nullptr) {
        (void)::RegNotifyChangeKeyValue(
            slot->key,
            slot->watch_subtree,
            slot->notify_filter,
            slot->event,
            TRUE);
    }
    const HWND hwnd = slot->target_hwnd;
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        (void)::PostMessageW(hwnd, kMsgTabRegChanged, 0, 0);
    }
}

void SettingsDialogWindow::UpdateTabRegWatch(bool active) noexcept {
    const bool want_active = active && mode_ == DialogMode::FullSettings && IsValid();
    if (want_active && tab_reg_watch_active_ && tab_reg_watch_tab_ == active_tab_ &&
        !color_filtering_watching_parent_) {
        return;
    }

    // Tear down any previous tab's registry watches first (blocks until in-flight callbacks finish).
    tab_reg_watch_active_ = false;
    color_filtering_watching_parent_ = false;
    for (auto& slot : tab_reg_watches_) {
        if (slot.wait_handle != nullptr) {
            (void)::UnregisterWaitEx(slot.wait_handle, INVALID_HANDLE_VALUE);
            slot.wait_handle = nullptr;
        }
        if (slot.event != nullptr) {
            ::CloseHandle(slot.event);
            slot.event = nullptr;
        }
        if (slot.key != nullptr) {
            ::RegCloseKey(slot.key);
            slot.key = nullptr;
        }
        slot.target_hwnd = nullptr;
        slot.watch_subtree = TRUE;
        slot.notify_filter = 0;
    }
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTabRegRefreshTimerId);
    }

    if (!want_active) {
        return;
    }

    const HWND target_hwnd = GetHwnd();
    size_t next_slot = 0;
    auto arm_slot = [&](HKEY root,
                        const wchar_t* const* subkeys,
                        size_t count,
                        BOOL watch_subtree,
                        DWORD notify_filter) noexcept -> bool {
        if (next_slot >= tab_reg_watches_.size()) {
            return false;
        }
        HKEY hkey = nullptr;
        for (size_t i = 0; i < count; ++i) {
            if (::RegOpenKeyExW(
                    root,
                    subkeys[i],
                    0,
                    KEY_NOTIFY | KEY_WOW64_64KEY,
                    &hkey) == ERROR_SUCCESS) {
                break;
            }
            hkey = nullptr;
        }
        if (hkey == nullptr) {
            return false;
        }
        // Auto-reset event ensures RegisterWaitForSingleObject never re-triggers while callback runs.
        HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (ev == nullptr) {
            ::RegCloseKey(hkey);
            return false;
        }
        TabRegWatchSlot& slot = tab_reg_watches_[next_slot];
        slot.key = hkey;
        slot.event = ev;
        slot.target_hwnd = target_hwnd;
        slot.watch_subtree = watch_subtree;
        slot.notify_filter = notify_filter | REG_NOTIFY_THREAD_AGNOSTIC;
        if (::RegNotifyChangeKeyValue(
                slot.key,
                slot.watch_subtree,
                slot.notify_filter,
                slot.event,
                TRUE) != ERROR_SUCCESS ||
            ::RegisterWaitForSingleObject(
                &slot.wait_handle,
                slot.event,
                &SettingsDialogWindow::OnTabRegChanged,
                &slot,
                INFINITE,
                WT_EXECUTEDEFAULT) == FALSE) {
            ::CloseHandle(slot.event);
            slot.event = nullptr;
            ::RegCloseKey(slot.key);
            slot.key = nullptr;
            slot.wait_handle = nullptr;
            slot.target_hwnd = nullptr;
            slot.notify_filter = 0;
            return false;
        }
        ++next_slot;
        return true;
    };

    constexpr DWORD kTreeFilter = REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET;
    constexpr DWORD kValueFilter = REG_NOTIFY_CHANGE_LAST_SET;

    switch (active_tab_) {
        case NavTab::Personalization: {
            static constexpr const wchar_t* kLockScreenHkcu[] = {
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Lock Screen",
            };
            static constexpr const wchar_t* kLockScreenPolicy[] = {
                L"SOFTWARE\\Policies\\Microsoft\\Windows\\System",
            };
            arm_slot(HKEY_CURRENT_USER, kLockScreenHkcu, std::size(kLockScreenHkcu), TRUE, kTreeFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kLockScreenPolicy, std::size(kLockScreenPolicy), FALSE, kValueFilter);
            break;
        }
        case NavTab::Display: {
            static constexpr const wchar_t* kIcmHkcu[] = {
                L"Software\\Microsoft\\Windows NT\\CurrentVersion\\ICM\\ProfileAssociations\\Display",
                L"Software\\Microsoft\\Windows NT\\CurrentVersion\\ICM\\ProfileAssociations",
                L"Software\\Microsoft\\Windows NT\\CurrentVersion\\ICM",
            };
            static constexpr const wchar_t* kDisplayClassHklm[] = {
                L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e96e-e325-11ce-bfc1-08002be10318}",
            };
            static constexpr const wchar_t* kGraphicsHklm[] = {
                L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",
            };
            static constexpr const wchar_t* kGameBarHkcu[] = {
                L"Software\\Microsoft\\GameBar",
            };
            static constexpr const wchar_t* kDxGpuHkcu[] = {
                L"Software\\Microsoft\\DirectX\\UserGpuPreferences",
            };
            static constexpr const wchar_t* kStorageSenseHkcu[] = {
                L"Software\\Microsoft\\Windows\\CurrentVersion\\StorageSense\\Parameters\\StoragePolicy",
            };
            static constexpr const wchar_t* kPowerSchemesHklm[] = {
                L"SYSTEM\\CurrentControlSet\\Control\\Power\\User\\PowerSchemes",
            };
            arm_slot(HKEY_CURRENT_USER, kIcmHkcu, std::size(kIcmHkcu), TRUE, kTreeFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kDisplayClassHklm, std::size(kDisplayClassHklm), TRUE, kTreeFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kGraphicsHklm, std::size(kGraphicsHklm), FALSE, kValueFilter);
            arm_slot(HKEY_CURRENT_USER, kGameBarHkcu, std::size(kGameBarHkcu), FALSE, kValueFilter);
            arm_slot(HKEY_CURRENT_USER, kDxGpuHkcu, std::size(kDxGpuHkcu), FALSE, kValueFilter);
            arm_slot(HKEY_CURRENT_USER, kStorageSenseHkcu, std::size(kStorageSenseHkcu), FALSE, kValueFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kPowerSchemesHklm, std::size(kPowerSchemesHklm), TRUE, kTreeFilter);
            break;
        }
        case NavTab::Devices: {
            static constexpr const wchar_t* kColorFilterHkcu[] = {
                L"Software\\Microsoft\\ColorFiltering",
            };
            static constexpr const wchar_t* kColorFilterParent[] = {
                L"Software\\Microsoft",
            };
            static constexpr const wchar_t* kPrintersHklm[] = {
                L"SYSTEM\\CurrentControlSet\\Control\\Print\\Printers",
            };
            static constexpr const wchar_t* kDefaultPrinterHkcu[] = {
                L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Windows",
            };
            if (!arm_slot(HKEY_CURRENT_USER, kColorFilterHkcu, std::size(kColorFilterHkcu), FALSE, kValueFilter)) {
                if (arm_slot(
                        HKEY_CURRENT_USER,
                        kColorFilterParent,
                        std::size(kColorFilterParent),
                        FALSE,
                        REG_NOTIFY_CHANGE_NAME)) {
                    color_filtering_watching_parent_ = true;
                }
            }
            arm_slot(HKEY_LOCAL_MACHINE, kPrintersHklm, std::size(kPrintersHklm), TRUE, kTreeFilter);
            arm_slot(HKEY_CURRENT_USER, kDefaultPrinterHkcu, std::size(kDefaultPrinterHkcu), FALSE, kValueFilter);
            break;
        }
        case NavTab::Network: {
            static constexpr const wchar_t* kInternetSettingsHkcu[] = {
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings",
            };
            arm_slot(HKEY_CURRENT_USER, kInternetSettingsHkcu, std::size(kInternetSettingsHkcu), FALSE, kValueFilter);
            break;
        }
        case NavTab::TimeAndLanguage: {
            static constexpr const wchar_t* kUserProfileHkcu[] = {
                L"Control Panel\\International\\User Profile",
            };
            static constexpr const wchar_t* kImeSettingsChs[] = {
                L"Software\\Microsoft\\InputMethod\\Settings\\CHS",
            };
            static constexpr const wchar_t* kImeCandChs[] = {
                L"Software\\Microsoft\\InputMethod\\CandidateWindow\\CHS",
            };
            static constexpr const wchar_t* kW32TimeHklm[] = {
                L"SYSTEM\\CurrentControlSet\\Services\\W32Time\\Parameters",
            };
            arm_slot(HKEY_CURRENT_USER, kUserProfileHkcu, std::size(kUserProfileHkcu), TRUE, kTreeFilter);
            arm_slot(HKEY_CURRENT_USER, kImeSettingsChs, std::size(kImeSettingsChs), TRUE, kTreeFilter);
            arm_slot(HKEY_CURRENT_USER, kImeCandChs, std::size(kImeCandChs), TRUE, kTreeFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kW32TimeHklm, std::size(kW32TimeHklm), FALSE, kValueFilter);
            break;
        }
        case NavTab::Security: {
            static constexpr const wchar_t* kDefenderHklm[] = {
                L"SOFTWARE\\Microsoft\\Windows Defender",
            };
            static constexpr const wchar_t* kFirewallHklm[] = {
                L"SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy",
            };
            arm_slot(HKEY_LOCAL_MACHINE, kDefenderHklm, std::size(kDefenderHklm), TRUE, kTreeFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kFirewallHklm, std::size(kFirewallHklm), TRUE, kTreeFilter);
            break;
        }
        case NavTab::WindowsUpdate: {
            static constexpr const wchar_t* kWuUxHklm[] = {
                L"SOFTWARE\\Microsoft\\WindowsUpdate\\UX\\Settings",
            };
            static constexpr const wchar_t* kWuPolicySettingsHklm[] = {
                L"SOFTWARE\\Microsoft\\WindowsUpdate\\UpdatePolicy\\Settings",
            };
            static constexpr const wchar_t* kWuPoliciesHklm[] = {
                L"SOFTWARE\\Policies\\Microsoft\\Windows\\WindowsUpdate",
            };
            static constexpr const wchar_t* kWuAutoUpdateHklm[] = {
                L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Auto Update",
            };
            arm_slot(HKEY_LOCAL_MACHINE, kWuUxHklm, std::size(kWuUxHklm), FALSE, kValueFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kWuPolicySettingsHklm, std::size(kWuPolicySettingsHklm), FALSE, kValueFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kWuPoliciesHklm, std::size(kWuPoliciesHklm), TRUE, kTreeFilter);
            arm_slot(HKEY_LOCAL_MACHINE, kWuAutoUpdateHklm, std::size(kWuAutoUpdateHklm), TRUE, kTreeFilter);
            break;
        }
        case NavTab::About: {
            static constexpr const wchar_t* kComputerNameHklm[] = {
                L"SYSTEM\\CurrentControlSet\\Control\\ComputerName\\ComputerName",
            };
            arm_slot(HKEY_LOCAL_MACHINE, kComputerNameHklm, std::size(kComputerNameHklm), FALSE, kValueFilter);
            break;
        }
        default:
            break;
    }

    tab_reg_watch_tab_ = active_tab_;
    tab_reg_watch_active_ = (next_slot > 0);
}

void SettingsDialogWindow::HandleTabRegWatchDebounce() {
    if (!is_visible_ || mode_ != DialogMode::FullSettings) {
        return;
    }
    switch (active_tab_) {
        case NavTab::Personalization:
            RefreshLockScreenInfoAsync(true);
            EnsurePersonalizationLockScreenLoaded(true);
            break;
        case NavTab::Display:
            RefreshDisplayAndPowerAsync(true);
            break;
        case NavTab::Devices:
            if (color_filtering_watching_parent_) {
                HKEY probe = nullptr;
                if (::RegOpenKeyExW(
                        HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\ColorFiltering",
                        0,
                        KEY_NOTIFY | KEY_WOW64_64KEY,
                        &probe) == ERROR_SUCCESS) {
                    ::RegCloseKey(probe);
                    UpdateTabRegWatch(true);
                }
            }
            if (SyncLiveDeviceInputSnapshots() && root_widget_) {
                root_widget_->RebuildRows();
            }
            RefreshPrintersAsync();
            break;
        case NavTab::Network:
            RefreshProxyAsync(true);
            break;
        case NavTab::TimeAndLanguage:
            RefreshTimeAndInputAsync(true);
            break;
        case NavTab::Security:
            if (!defender_status_loading_) {
                RefreshDefenderStatusAsync();
            }
            break;
        case NavTab::WindowsUpdate:
            RefreshWindowsUpdatePolicyOnly();
            break;
        case NavTab::About:
            RefreshDeviceAboutAsync(true);
            break;
        default:
            break;
    }
}

void SettingsDialogWindow::HandleDeviceChangeDebounce() {
    if (!is_visible_ || mode_ != DialogMode::FullSettings) {
        return;
    }
    switch (active_tab_) {
        case NavTab::Display:
            RefreshStorageOverviewAsync();
            break;
        case NavTab::Devices:
            RefreshPrintersAsync();
            break;
        case NavTab::About:
            RefreshDeviceAboutAsync(true);
            break;
        case NavTab::LiteShell:
            recording_gpus_refreshed_at_ = {};
            if (!recording_gpus_loading_) {
                RefreshRecordingGpusAsync();
            }
            break;
        default:
            break;
    }
}

void SettingsDialogWindow::RefreshShellExtensionsCatalogAsync() {
    if (shell_ext_scanning_ || ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        return;
    }
    shell_ext_scanning_ = true;
    const uint64_t seq = ++shell_ext_scan_seq_;
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;
    ctx_.threadPool->SubmitMta([this, weak_alive, bus, seq]() {
        shell_view::ShellContextExtensionManager::Instance().RefreshCatalog();
        bus->PostCallbackToMainThread([this, weak_alive, seq]() {
            auto guard = weak_alive.lock();
            if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                seq != shell_ext_scan_seq_) {
                return;
            }
            shell_ext_scanning_ = false;
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::TaskbarAndPanels && root_widget_) {
                root_widget_->RebuildRows();
            }
        });
    });
}

void SettingsDialogWindow::RefreshActiveTabOnEnter(NavTab tab, bool is_fresh_open) {
    if (is_fresh_open) {
        displays_refreshed_at_ = {};
        system_power_refreshed_at_ = {};
        storage_overview_refreshed_at_ = {};
        hardware_refreshed_at_ = {};
        printers_refreshed_at_ = {};
        datetime_refreshed_at_ = {};
        input_refreshed_at_ = {};
        proxy_refreshed_at_ = {};
        vpn_refreshed_at_ = {};
        lock_screen_refreshed_at_ = {};
        privacy_refreshed_at_ = {};
        defender_refreshed_at_ = {};
        wu_refreshed_at_ = {};
        device_about_refreshed_at_ = {};
        recording_gpus_refreshed_at_ = {};
    }

    constexpr auto kHeavyServiceTtl = std::chrono::seconds(120);
    constexpr auto kStaticHwTtl = std::chrono::seconds(300);

    switch (tab) {
        case NavTab::Personalization:
            RefreshLockScreenInfoAsync(true);
            EnsurePersonalizationWallpapersLoaded(true);
            EnsurePersonalizationLockScreenLoaded(false);
            break;
        case NavTab::TaskbarAndPanels:
            if (ctx_.configCenter != nullptr &&
                ctx_.configCenter->GetConfig().file_manager.enable_third_party_context_menu) {
                RefreshShellExtensionsCatalogAsync();
            }
            break;
        case NavTab::Display:
            RefreshDisplayAndPowerAsync(true);
            RefreshStorageOverviewAsync();
            break;
        case NavTab::Devices:
            RefreshHardwareAsync(true);
            RefreshMouseSettingsSnapshot();
            RefreshAccessibilityAndInputExtras();
            RefreshPrintersAsync();
            EnsureBluetoothLoaded();
            break;
        case NavTab::Network:
            RefreshProxyAsync(true);
            EnsureRadioNetworkLoaded();
            RefreshVpnEntriesAsync();
            if (!expanded_adapter_guid_.empty()) {
                RefreshAdapterDetailsAsync(expanded_adapter_guid_, true);
            }
            break;
        case NavTab::TimeAndLanguage:
            RefreshTimeAndInputAsync(true);
            break;
        case NavTab::Security:
            if (ctx_.privacyService != nullptr) {
                privacy_usage_ = ctx_.privacyService->GetUsageSnapshot();
            }
            RefreshPrivacyConsentAsync();
            if (!defender_status_loading_) {
                RefreshDefenderStatusAsync();
            }
            break;
        case NavTab::WindowsUpdate:
            RefreshWindowsUpdatePolicyOnly(false);
            if (!wu_loaded_ || !IsSnapshotFresh(wu_refreshed_at_, kHeavyServiceTtl)) {
                RefreshWindowsUpdateSnapshotAsync(false, false);
            }
            break;
        case NavTab::About:
            RefreshDeviceAboutAsync(true);
            if (!activation_loading_ &&
                (is_fresh_open || !activation_snapshot_.queried ||
                 !activation_snapshot_.query_succeeded ||
                 activation_snapshot_.status != os::WindowsLicenseStatus::Licensed)) {
                RefreshWindowsActivationAsync();
            }
            break;
        case NavTab::LiteShell:
            if (update_service_ != nullptr) {
                update_snapshot_ = update_service_->GetSnapshot();
            }
            ocr_download_snapshot_ = os::OcrModelManager::Instance().GetSnapshot();
            if ((!recording_gpus_loaded_ || !IsSnapshotFresh(recording_gpus_refreshed_at_, kStaticHwTtl)) &&
                !recording_gpus_loading_) {
                RefreshRecordingGpusAsync();
            }
            break;
        default:
            break;
    }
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

    const float nom_w_dip = (mode == DialogMode::StandaloneUninstall)
        ? kUninstallWidthDip
        : (std::max)(kMinSettingsWidthDip, saved_normal_size_dip_.width);
    const float nom_h_dip = (mode == DialogMode::StandaloneUninstall)
        ? kUninstallHeightDip
        : (std::max)(kMinSettingsHeightDip, saved_normal_size_dip_.height);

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
    if (window_is_resizable_mode_ && (::IsZoomed(GetHwnd()) || ::IsIconic(GetHwnd()))) {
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

void SettingsDialogWindow::SaveCurrentWindowGeometry() noexcept {
    if (!window_is_resizable_mode_ || mode_ != DialogMode::FullSettings || !IsValid()) {
        return;
    }
    HWND hwnd = GetHwnd();
    if (::IsIconic(hwnd) != FALSE) {
        return;
    }
    saved_maximized_ = (::IsZoomed(hwnd) != FALSE);

    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (::GetWindowPlacement(hwnd, &wp) != FALSE) {
        const uint32_t dpi = GetDpi();
        const int32_t norm_w_px = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
        const int32_t norm_h_px = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
        if (norm_w_px > 0 && norm_h_px > 0) {
            saved_normal_size_dip_.width = std::clamp(
                PhysicalToDip(norm_w_px, dpi), kMinSettingsWidthDip, 2400.0f);
            saved_normal_size_dip_.height = std::clamp(
                PhysicalToDip(norm_h_px, dpi), kMinSettingsHeightDip, 1800.0f);
        }
    }
}

LRESULT SettingsDialogWindow::PerformNcHitTest(POINT screen_pt) const noexcept {
    HWND hwnd = GetHwnd();
    if (hwnd == nullptr || !window_is_resizable_mode_) {
        return HTCLIENT;
    }

    RECT win_rc{};
    ::GetWindowRect(hwnd, &win_rc);
    if (!::PtInRect(&win_rc, screen_pt)) {
        return HTNOWHERE;
    }

    const bool allow_frame_ops = (active_modal_ == OverlayModalKind::None);
    const bool is_zoomed = (::IsZoomed(hwnd) != FALSE);
    if (allow_frame_ops && !is_zoomed) {
        const uint32_t dpi = GetDpi();
        const int32_t side_border_px = DipToPhysical(6.0f, dpi);
        const int32_t right_body_border_px = DipToPhysical(4.0f, dpi);
        const int32_t top_border_px = DipToPhysical(4.0f, dpi);
        const bool top = (screen_pt.y < win_rc.top + top_border_px);
        const bool bottom = (screen_pt.y >= win_rc.bottom - side_border_px);
        const bool corner_y = (screen_pt.y < win_rc.top + side_border_px) || bottom;
        const bool left = (screen_pt.x < win_rc.left + side_border_px);
        const bool right =
            (screen_pt.x >= win_rc.right - (corner_y ? side_border_px : right_body_border_px));

        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
    }

    POINT client_pt = screen_pt;
    ::ScreenToClient(hwnd, &client_pt);
    const uint32_t dpi = GetDpi();
    const PointF win_dip{
        PhysicalToDip(client_pt.x, dpi),
        PhysicalToDip(client_pt.y, dpi),
    };

    if (root_widget_ != nullptr && win_dip.y < kHeaderHeightDip) {
        return root_widget_->HitTestHeaderNonClient(win_dip);
    }
    return HTCLIENT;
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
            ::ValidateRect(GetHwnd(), nullptr);
        }
    }
    if (is_visible_ && mode_ == DialogMode::FullSettings && active_tab_ == NavTab::Display) {
        RefreshDisplayAndPowerAsync(true);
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
    // Let Win32Window::HandleMessage handle WM_ERASEBKGND via PatBlt(BLACKNESS) so DWM
    // WS_OVERLAPPEDWINDOW glass composition always sees a transparent 0x00000000 redirection base.
    if (window_is_resizable_mode_) {
        if (msg == WM_NCCALCSIZE) {
            if (wparam == FALSE) {
                return 0;
            }
            if (lparam != 0 && ::IsZoomed(GetHwnd())) {
                auto* ncp = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
                const uint32_t dpi = GetDpi();
                const int frame_x = ::GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) +
                                    ::GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                const int frame_y = ::GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) +
                                    ::GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                ncp->rgrc[0].left += frame_x;
                ncp->rgrc[0].top += frame_y;
                ncp->rgrc[0].right -= frame_x;
                ncp->rgrc[0].bottom -= frame_y;

                if (HMONITOR hmon = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST)) {
                    MONITORINFO mi{};
                    mi.cbSize = sizeof(mi);
                    if (::GetMonitorInfoW(hmon, &mi) != FALSE) {
                        ncp->rgrc[0].left = (std::max)(ncp->rgrc[0].left, mi.rcWork.left);
                        ncp->rgrc[0].top = (std::max)(ncp->rgrc[0].top, mi.rcWork.top);
                        ncp->rgrc[0].right = (std::min)(ncp->rgrc[0].right, mi.rcWork.right);
                        ncp->rgrc[0].bottom = (std::min)(ncp->rgrc[0].bottom, mi.rcWork.bottom);
                    }
                }
            }
            return 0;
        }

        if (msg == WM_NCACTIVATE) {
            return ::DefWindowProcW(GetHwnd(), WM_NCACTIVATE, wparam, static_cast<LPARAM>(-1));
        }

        if (msg == WM_NCHITTEST) {
            const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            return PerformNcHitTest(pt);
        }

        if (msg == WM_NCMOUSEMOVE) {
            if (!tracking_nc_mouse_leave_ && IsValid()) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE | TME_NONCLIENT;
                tme.hwndTrack = GetHwnd();
                if (::TrackMouseEvent(&tme) != FALSE) {
                    tracking_nc_mouse_leave_ = true;
                }
            }
            const bool over_max = (wparam == HTMAXBUTTON);
            if (!over_max) {
                nc_max_btn_pressed_ = false;
            }
            if (root_widget_ != nullptr) {
                root_widget_->SetMaximizeButtonNcState(over_max, over_max && nc_max_btn_pressed_);
            }
            if (over_max) {
                return 0;
            }
        } else if (msg == WM_NCMOUSELEAVE) {
            tracking_nc_mouse_leave_ = false;
            nc_max_btn_pressed_ = false;
            if (root_widget_ != nullptr) {
                root_widget_->SetMaximizeButtonNcState(false, false);
            }
            return 0;
        } else if (msg == WM_MOUSEMOVE) {
            if (nc_max_btn_pressed_ || root_widget_ != nullptr) {
                nc_max_btn_pressed_ = false;
                if (root_widget_ != nullptr) {
                    root_widget_->SetMaximizeButtonNcState(false, false);
                }
            }
        } else if (msg == WM_NCLBUTTONDOWN || msg == WM_NCRBUTTONDOWN) {
            ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
            if (msg == WM_NCLBUTTONDOWN && wparam == HTMAXBUTTON) {
                nc_max_btn_pressed_ = true;
                if (root_widget_ != nullptr) {
                    root_widget_->SetMaximizeButtonNcState(true, true);
                }
                return 0;
            }
        } else if (msg == WM_NCLBUTTONUP && wparam == HTMAXBUTTON) {
            nc_max_btn_pressed_ = false;
            if (root_widget_ != nullptr) {
                root_widget_->SetMaximizeButtonNcState(true, false);
            }
            ::ShowWindow(GetHwnd(), ::IsZoomed(GetHwnd()) ? SW_RESTORE : SW_MAXIMIZE);
            return 0;
        } else if (msg == WM_GETMINMAXINFO) {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
            if (mmi != nullptr) {
                const uint32_t dpi = GetDpi();
                mmi->ptMinTrackSize.x = DipToPhysical(kMinSettingsWidthDip, dpi);
                mmi->ptMinTrackSize.y = DipToPhysical(kMinSettingsHeightDip, dpi);
            }
            return 0;
        } else if (msg == WM_SYSCOMMAND) {
            if ((wparam & 0xFFF0) == SC_MINIMIZE) {
                core::SwapChainSurface::NotifyWindowBeforeMinimize(GetHwnd());
            }
        } else if (msg == WM_SIZE) {
            const int32_t w_px = (std::max)(1, static_cast<int32_t>(LOWORD(lparam)));
            const int32_t h_px = (std::max)(1, static_cast<int32_t>(HIWORD(lparam)));
            const bool is_max = (wparam == SIZE_MAXIMIZED);
            is_window_maximized_ = is_max;
            ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
            if (root_widget_ != nullptr) {
                root_widget_->SetWindowMaximizedState(is_max);
            }
            if (wparam == SIZE_MINIMIZED) {
                if (root_widget_ != nullptr) {
                    root_widget_->ReleaseColorPickerGradientCaches();
                }
                surface_.SuspendSurfaceResources();
            } else if (surface_.IsValid()) {
                surface_.Resize(w_px, h_px, GetDpi());
                widget_host_.SetDpi(GetDpi());
                widget_host_.UpdateLayout(surface_.GetSizeDip());
                if (!is_opening_ && is_visible_) {
                    SaveCurrentWindowGeometry();
                    if (!in_paint_) {
                        ScopedFlagGuard paint_guard(in_paint_);
                        widget_host_.RenderToSurface();
                        ::ValidateRect(GetHwnd(), nullptr);
                    }
                }
            }
            return 0;
        } else if (msg == WM_MOVE) {
            active_monitor_ = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST);
            if (!is_opening_ && is_visible_ && !::IsIconic(GetHwnd()) && !::IsZoomed(GetHwnd())) {
                user_dragged_position_ = true;
                target_bounds_px_ = GetWindowBounds();
            }
        }
    }

    if (msg == WM_DISPLAYCHANGE) {
        OnDisplayTopologyChanged();
        return 0;
    }

    if (msg == WM_POWERBROADCAST &&
        (wparam == PBT_APMPOWERSTATUSCHANGE || wparam == PBT_POWERSETTINGCHANGE)) {
        last_known_power_saver_active_ = os::PowerAndSession::IsEffectivePowerSaverActive();
        if (is_visible_ && mode_ == DialogMode::FullSettings) {
            if (active_tab_ == NavTab::Display) {
                RefreshSystemAndPowerSnapshots();
                if (root_widget_) {
                    root_widget_->RebuildRows();
                }
            } else if (active_tab_ == NavTab::Personalization) {
                if (root_widget_) {
                    root_widget_->RebuildRows();
                }
            }
        }
        return TRUE;
    }

    if (msg == WM_TIMECHANGE) {
        if (is_visible_ && mode_ == DialogMode::FullSettings &&
            active_tab_ == NavTab::TimeAndLanguage) {
            RefreshTimeAndInputAsync(true);
        }
        return 0;
    }

    if (msg == WM_INPUTLANGCHANGE) {
        if (is_visible_ && mode_ == DialogMode::FullSettings &&
            active_tab_ == NavTab::TimeAndLanguage) {
            RefreshTimeAndInputAsync(true);
        }
        // Must fall through to DefWindowProcW so child EDIT controls receive WM_INPUTLANGCHANGE.
    }

    if (msg == WM_DEVICECHANGE) {
        if ((wparam == DBT_DEVICEARRIVAL || wparam == DBT_DEVICEREMOVECOMPLETE ||
             wparam == DBT_DEVNODES_CHANGED) &&
            is_visible_ && mode_ == DialogMode::FullSettings && IsValid()) {
            if (active_tab_ == NavTab::Display || active_tab_ == NavTab::Devices ||
                active_tab_ == NavTab::About || active_tab_ == NavTab::LiteShell) {
                (void)::SetTimer(GetHwnd(), kDeviceChangeRefreshTimerId, 250, nullptr);
            }
        }
    }

    if (msg == WM_SPOOLERSTATUS) {
        if (is_visible_ && mode_ == DialogMode::FullSettings &&
            active_tab_ == NavTab::Devices && IsValid()) {
            (void)::SetTimer(GetHwnd(), kDeviceChangeRefreshTimerId, 250, nullptr);
        }
    }

    if (msg == WM_SETTINGCHANGE) {
        const wchar_t* area = reinterpret_cast<const wchar_t*>(lparam);
        if (wparam == SPI_SETCLIENTAREAANIMATION || (wparam == 0 && lparam == 0)) {
            os::PowerAndSession::InvalidateSystemUiAnimationCache();
            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                active_tab_ == NavTab::Personalization && root_widget_) {
                root_widget_->RebuildRows();
            }
        }
        if (is_visible_ && mode_ == DialogMode::FullSettings && root_widget_) {
            if (active_tab_ == NavTab::Devices) {
                if (SyncLiveDeviceInputSnapshots()) {
                    root_widget_->RebuildRows();
                }
                if (area != nullptr &&
                    (::_wcsicmp(area, L"devices") == 0 || ::_wcsicmp(area, L"windows") == 0)) {
                    RefreshPrintersAsync();
                }
            } else if (active_tab_ == NavTab::TimeAndLanguage &&
                       (wparam == SPI_SETDEFAULTINPUTLANG ||
                        wparam == SPI_SETTHREADLOCALINPUTSETTINGS ||
                        area == nullptr ||
                        ::_wcsicmp(area, L"intl") == 0 || ::_wcsicmp(area, L"Policy") == 0)) {
                RefreshTimeAndInputAsync(true);
            } else if (active_tab_ == NavTab::Network &&
                       (area == nullptr || ::_wcsicmp(area, L"Internet Settings") == 0)) {
                RefreshProxyAsync(true);
            }
        }
        if (wparam == SPI_SETCLIENTAREAANIMATION || (wparam == 0 && lparam == 0)) {
            return 0;
        }
    }

    if (msg == WM_ACTIVATE && LOWORD(wparam) != WA_INACTIVE) {
        const HWND prev_hwnd = reinterpret_cast<HWND>(lparam);
        DWORD prev_pid = 0;
        if (prev_hwnd != nullptr) {
            (void)::GetWindowThreadProcessId(prev_hwnd, &prev_pid);
        }
        const bool from_external_window =
            (prev_hwnd == nullptr || prev_pid != ::GetCurrentProcessId());
        if (from_external_window && is_visible_ && !is_opening_ &&
            mode_ == DialogMode::FullSettings &&
            active_modal_ == OverlayModalKind::None && root_widget_) {
            switch (active_tab_) {
                case NavTab::Devices:
                    if (SyncLiveDeviceInputSnapshots()) {
                        root_widget_->RebuildRows();
                    }
                    RefreshHardwareAsync(true);
                    break;
                case NavTab::Display:
                    RefreshDisplayAndPowerAsync(true);
                    break;
                case NavTab::TimeAndLanguage:
                    RefreshTimeAndInputAsync(true);
                    break;
                case NavTab::Network:
                    RefreshProxyAsync(true);
                    break;
                default:
                    break;
            }
        }
    }

    if (msg == kMsgTabRegChanged) {
        if (is_visible_ && mode_ == DialogMode::FullSettings && IsValid()) {
            (void)::SetTimer(GetHwnd(), kTabRegRefreshTimerId, 180, nullptr);
        }
        return 0;
    }

    if (msg == WM_TIMER && wparam == kTabRegRefreshTimerId) {
        if (IsValid()) {
            ::KillTimer(GetHwnd(), kTabRegRefreshTimerId);
        }
        HandleTabRegWatchDebounce();
        return 0;
    }

    if (msg == WM_TIMER && wparam == kDeviceChangeRefreshTimerId) {
        if (IsValid()) {
            ::KillTimer(GetHwnd(), kDeviceChangeRefreshTimerId);
        }
        HandleDeviceChangeDebounce();
        return 0;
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

    // Header bar drag support (compact non-resizable popup mode; FullSettings uses native HTCAPTION)
    if (!window_is_resizable_mode_ && msg == WM_LBUTTONDOWN && root_widget_ != nullptr) {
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

void SettingsDialogWindow::PrewarmSettingsStatesAsync(NavTab priority_tab) {
    if (ctx_.threadPool == nullptr || ctx_.eventBus == nullptr || !alive_token_) {
        return;
    }
    constexpr auto kDynamicTtl = std::chrono::seconds(30);
    constexpr auto kStaticHwTtl = std::chrono::seconds(300);

    const bool need_lock = (priority_tab != NavTab::Personalization) &&
        (!lock_screen_loaded_ || !IsSnapshotFresh(lock_screen_refreshed_at_, kDynamicTtl)) &&
        !lock_screen_loading_;
    const bool need_disp_pwr = (priority_tab != NavTab::Display) &&
        (!displays_loaded_ || !IsSnapshotFresh(displays_refreshed_at_, kDynamicTtl) ||
         !system_power_snapshots_loaded_ || !IsSnapshotFresh(system_power_refreshed_at_, kDynamicTtl)) &&
        !display_power_loading_;
    const bool need_hw = (priority_tab != NavTab::Devices) &&
        (!hardware_loaded_ || !IsSnapshotFresh(hardware_refreshed_at_, kDynamicTtl)) &&
        !hardware_loading_;
    const bool need_proxy = (priority_tab != NavTab::Network) &&
        (!proxy_loaded_ || !IsSnapshotFresh(proxy_refreshed_at_, kDynamicTtl)) &&
        !proxy_loading_;
    const bool need_time_input = (priority_tab != NavTab::TimeAndLanguage) &&
        (!datetime_loaded_ || !IsSnapshotFresh(datetime_refreshed_at_, kDynamicTtl) ||
         !input_snapshot_loaded_ || !IsSnapshotFresh(input_refreshed_at_, kDynamicTtl)) &&
        !time_input_loading_;
    const bool need_about = (priority_tab != NavTab::About) &&
        (!device_about_loaded_ || !IsSnapshotFresh(device_about_refreshed_at_, kStaticHwTtl)) &&
        !device_about_loading_;
    const bool need_rec_gpus =
        (!recording_gpus_loaded_ || !IsSnapshotFresh(recording_gpus_refreshed_at_, kStaticHwTtl)) &&
        !recording_gpus_loading_;
    const bool need_privacy = (priority_tab != NavTab::Security) &&
        (!privacy_consent_loaded_ || !IsSnapshotFresh(privacy_refreshed_at_, kDynamicTtl)) &&
        !privacy_consent_loading_ && !privacy_op_busy_;
    const bool need_defender = (priority_tab != NavTab::Security) &&
        (!defender_status_loaded_ || !IsSnapshotFresh(defender_refreshed_at_, kDynamicTtl)) &&
        !defender_status_loading_;
    const bool need_storage = (priority_tab != NavTab::Display) &&
        (!storage_overview_loaded_ || !IsSnapshotFresh(storage_overview_refreshed_at_, kDynamicTtl)) &&
        !storage_overview_loading_;
    const bool need_printers = (priority_tab != NavTab::Devices) &&
        (!printers_loaded_ || !IsSnapshotFresh(printers_refreshed_at_, kDynamicTtl)) &&
        !printers_loading_;
    const bool need_vpn = (priority_tab != NavTab::Network) &&
        (!vpn_loaded_ || !IsSnapshotFresh(vpn_refreshed_at_, kDynamicTtl));
    const bool need_activation = (priority_tab != NavTab::About) &&
        (!activation_snapshot_.queried ||
         !activation_snapshot_.query_succeeded ||
         activation_snapshot_.status != os::WindowsLicenseStatus::Licensed) &&
        !activation_loading_;

    if (need_rec_gpus) {
        RefreshRecordingGpusAsync();
    }

    if (!need_lock && !need_disp_pwr && !need_hw && !need_proxy && !need_time_input && !need_about &&
        !need_privacy && !need_defender && !need_storage && !need_printers && !need_vpn &&
        !need_activation) {
        return;
    }
    if (prewarm_in_flight_) {
        return;
    }

    prewarm_in_flight_ = true;
    const uint64_t seq = ++prewarm_seq_;
    const bool is_english = I18n::IsEnglish();
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    auto* bus = ctx_.eventBus;

    ctx_.threadPool->SubmitMta(
        [this, weak_alive, bus, seq, is_english,
         need_lock, need_disp_pwr, need_hw, need_proxy, need_time_input, need_about,
         need_privacy, need_defender, need_storage, need_printers, need_vpn, need_activation]() {
            auto is_still_alive = [&]() -> bool {
                auto g = weak_alive.lock();
                return g && g->alive.load(std::memory_order_acquire);
            };

            if (need_privacy && is_still_alive()) {
                auto snap = os::PrivacyAccessService::QueryConsentSnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, snap = std::move(snap)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!privacy_consent_loading_ && !privacy_op_busy_) {
                            privacy_consent_ = std::move(snap);
                            privacy_consent_loaded_ = true;
                            privacy_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Security && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_storage && is_still_alive()) {
                auto snap = os::QueryStorageOverview();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, snap = std::move(snap)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!storage_overview_loading_) {
                            storage_overview_ = std::move(snap);
                            storage_overview_loaded_ = true;
                            storage_overview_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Display && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_printers && is_still_alive()) {
                auto snap = os::QueryPrintersSnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, snap = std::move(snap)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!printers_loading_) {
                            printers_snapshot_ = std::move(snap);
                            printers_loaded_ = true;
                            printers_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Devices && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_vpn && is_still_alive()) {
                auto entries = os::QueryVpnEntries();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, entries = std::move(entries)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        const bool changed = !vpn_loaded_ || (vpn_entries_ != entries);
                        vpn_entries_ = std::move(entries);
                        vpn_loaded_ = true;
                        vpn_refreshed_at_ = std::chrono::steady_clock::now();
                        if (changed && is_visible_ && mode_ == DialogMode::FullSettings &&
                            active_tab_ == NavTab::Network && root_widget_ &&
                            active_modal_ == OverlayModalKind::None &&
                            !vpn_adding_) {
                            root_widget_->RebuildRows();
                        }
                    });
            }

            if (need_activation && is_still_alive()) {
                auto snap = os::QueryWindowsActivationSnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, snap = std::move(snap)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!activation_loading_) {
                            activation_snapshot_ = std::move(snap);
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::About && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_defender && is_still_alive()) {
                auto snap = os::QueryDefenderStatusSnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, snap = std::move(snap)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!defender_status_loading_) {
                            defender_status_ = std::move(snap);
                            defender_status_loaded_ = true;
                            defender_refreshed_at_ = std::chrono::steady_clock::now();
                            if (!defender_prefs_draft_dirty_ ||
                                defender_status_.operating_mode == os::DefenderOperatingMode::Disabled) {
                                SyncDefenderPrefsDraftFromSnapshot();
                            } else {
                                defender_prefs_draft_dirty_ = HasDefenderPrefsDraftChanges();
                            }
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Security && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_disp_pwr && is_still_alive()) {
                auto disps = CollectDisplaySnapshots(is_english);
                auto pwr = os::QueryPowerSettings();
                auto gfx = os::QueryGraphicsSettings();
                auto sense = os::QueryStorageSenseSettings();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq,
                     disps = std::move(disps),
                     pwr = std::move(pwr),
                     gfx = std::move(gfx),
                     sense = std::move(sense)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!display_power_loading_) {
                            ApplyCollectedDisplaySnapshots(std::move(disps));
                            power_snapshot_ = std::move(pwr);
                            graphics_snapshot_ = std::move(gfx);
                            graphics_loaded_ = true;
                            storage_sense_ = std::move(sense);
                            storage_sense_loaded_ = true;
                            system_power_snapshots_loaded_ = true;
                            system_power_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Display && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_hw && is_still_alive()) {
                auto tp = os::QueryTouchpadSettings();
                auto ms = os::QueryMouseSettings();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, tp = std::move(tp), ms = std::move(ms)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!hardware_loading_) {
                            touchpad_snapshot_ = std::move(tp);
                            mouse_snapshot_ = std::move(ms);
                            mouse_snapshot_loaded_ = true;
                            hardware_loaded_ = true;
                            hardware_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Devices && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_proxy && is_still_alive()) {
                auto px = os::QuerySystemProxy();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, px = std::move(px)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!proxy_loading_) {
                            proxy_snapshot_ = std::move(px);
                            proxy_loaded_ = true;
                            proxy_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Network && root_widget_ &&
                                active_modal_ == OverlayModalKind::None &&
                                wifi_connect_mode_ == WifiConnectMode::None &&
                                !hotspot_editing_ &&
                                net_edit_mode_ == NetEditMode::None &&
                                !vpn_adding_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_time_input && is_still_alive()) {
                auto dt = os::QueryDateTimeSnapshot();
                auto inp = os::QueryInputSettingsSnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, dt = std::move(dt), inp = std::move(inp)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!time_input_loading_) {
                            const auto now = std::chrono::steady_clock::now();
                            datetime_snapshot_ = std::move(dt);
                            datetime_loaded_ = true;
                            datetime_refreshed_at_ = now;
                            input_snapshot_ = std::move(inp);
                            input_snapshot_loaded_ = true;
                            input_refreshed_at_ = now;
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::TimeAndLanguage && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_about && is_still_alive()) {
                auto dev = os::QueryDeviceAboutSnapshot();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, dev = std::move(dev)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!device_about_loading_) {
                            device_about_ = std::move(dev);
                            device_about_loaded_ = true;
                            device_about_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::About && root_widget_) {
                                root_widget_->RebuildRows();
                            }
                        }
                    });
            }

            if (need_lock && is_still_alive()) {
                auto info = os::QueryLockScreenWallpaperInfo();
                bus->PostCallbackToMainThread(
                    [this, weak_alive, seq, info = std::move(info)]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            seq != prewarm_seq_) {
                            return;
                        }
                        if (!lock_screen_loading_) {
                            used_winrt_apis_ = true;
                            lock_screen_info_ = std::move(info);
                            lock_screen_loaded_ = true;
                            lock_screen_refreshed_at_ = std::chrono::steady_clock::now();
                            if (is_visible_ && mode_ == DialogMode::FullSettings &&
                                active_tab_ == NavTab::Personalization) {
                                EnsurePersonalizationLockScreenLoaded(true);
                                if (root_widget_) {
                                    root_widget_->RebuildRows();
                                }
                            }
                        }
                    });
            }

            bus->PostCallbackToMainThread([this, weak_alive, seq]() {
                auto guard = weak_alive.lock();
                if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                    seq != prewarm_seq_) {
                    return;
                }
                prewarm_in_flight_ = false;
            });
        });
}

void SettingsDialogWindow::DestroyWindowIcons() noexcept {
    if (window_icon_big_ != nullptr) {
        ::DestroyIcon(window_icon_big_);
        window_icon_big_ = nullptr;
    }
    if (window_icon_small_ != nullptr) {
        ::DestroyIcon(window_icon_small_);
        window_icon_small_ = nullptr;
    }
}

void SettingsDialogWindow::RefreshSystemExtrasSnapshots() {
    RefreshDateTimeSnapshot();
    RefreshProxySnapshot();
    RefreshDeviceAboutSnapshot();
}

void SettingsDialogWindow::CopyTextToClipboardWithToast(
    const std::wstring& text,
    const std::wstring& toast_label) {
    if (text.empty()) {
        return;
    }
    if (::OpenClipboard(GetHwnd()) != FALSE) {
        ::EmptyClipboard();
        const size_t bytes = (text.size() + 1u) * sizeof(wchar_t);
        if (HGLOBAL hmem = ::GlobalAlloc(GMEM_MOVEABLE, bytes); hmem != nullptr) {
            if (void* dst = ::GlobalLock(hmem); dst != nullptr) {
                std::memcpy(dst, text.c_str(), bytes);
                ::GlobalUnlock(hmem);
            }
            if (::SetClipboardData(CF_UNICODETEXT, hmem) == nullptr) {
                ::GlobalFree(hmem);
            }
        }
        ::CloseClipboard();
        if (!toast_label.empty()) {
            ShowToastInfo(I18n::IsEnglish()
                ? std::format(L"Copied {}", toast_label)
                : ZhUiStr(std::format(L"已复制 {}", toast_label)));
        } else {
            ShowToastInfo(std::wstring(TrZhEn(L"已复制到剪贴板", L"Copied to clipboard")));
        }
    }
}

void SettingsDialogWindow::OpenQuickSettingsPage(events::QuickSettingsTargetPage page) {
    if (ctx_.eventBus == nullptr) {
        return;
    }
    events::RequestToggleFlyoutEvent ev{};
    ev.target = events::FlyoutKind::QuickSettings;
    ev.mode = events::FlyoutToggleMode::OpenOnly;
    ev.anchorMonitor = active_monitor_;
    ev.quickSettingsPage = page;
    ctx_.eventBus->Publish(ev);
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

void SettingsDialogWindow::SwitchNavTabImmediate(NavTab next_tab) {
    if (next_tab == NavTab::Launcher) {
        next_tab = NavTab::LiteShell;
    }
    if (active_tab_ == next_tab) {
        return;
    }
    if (active_tab_ == NavTab::Network && root_widget_) {
        if (wifi_connect_mode_ != WifiConnectMode::None) {
            root_widget_->ExitWifiConnectMode(false);
        }
        if (hotspot_editing_) {
            root_widget_->ExitHotspotEditMode(false);
        }
        if (net_edit_mode_ != NetEditMode::None && !net_edit_busy_) {
            root_widget_->ExitNetIpDnsEditMode(false);
        }
        if (vpn_adding_ && !vpn_create_busy_) {
            root_widget_->ExitVpnAddMode(false);
        }
    }
    active_tab_ = next_tab;
    SetRadioFullModeHold(is_visible_ && mode_ == DialogMode::FullSettings && next_tab == NavTab::Network);
    UpdateTabRegWatch(is_visible_ && mode_ == DialogMode::FullSettings);
    RefreshActiveTabOnEnter(next_tab, false);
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
        active_tab_ == NavTab::Security &&
        defender_prefs_draft_dirty_ &&
        !defender_op_busy_ &&
        ui::MessageDialogWindow::IsInitialized()) {
        auto alive = alive_token_;
        ui::MessageDialogRequest req{};
        req.owner_hwnd = is_visible_ ? GetHwnd() : nullptr;
        req.tone = ui::MessageDialogTone::Warning;
        req.title = std::wstring(TrZhEn(L"有未应用的防护设置", L"Unapplied protection settings"));
        req.message = std::wstring(TrZhEn(
            L"「防护设置」中有尚未应用的更改，是否立即应用（需要管理员权限）？",
            L"You have unapplied changes in Protection settings. Apply them now (requires administrator permission)?"));
        req.buttons.push_back(ui::MessageDialogButton{
            1, std::wstring(TrZhEn(L"应用", L"Apply")), ui::MessageDialogButtonStyle::Primary});
        req.buttons.push_back(ui::MessageDialogButton{
            2, std::wstring(TrZhEn(L"放弃更改", L"Discard")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            3, std::wstring(TrZhEn(L"取消", L"Cancel")), ui::MessageDialogButtonStyle::Secondary});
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
            ApplyDefenderPrefsBatchAsync([this, next_tab]() {
                SwitchNavTabImmediate(next_tab);
            });
            return;
        }
        if (mr.button_id == 2) {
            SyncDefenderPrefsDraftFromSnapshot();
            SwitchNavTabImmediate(next_tab);
            return;
        }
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
            1, std::wstring(TrZhEn(L"应用", L"Apply")), ui::MessageDialogButtonStyle::Primary});
        req.buttons.push_back(ui::MessageDialogButton{
            2, std::wstring(TrZhEn(L"放弃更改", L"Discard")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            3, std::wstring(TrZhEn(L"取消", L"Cancel")), ui::MessageDialogButtonStyle::Secondary});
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
        defender_prefs_draft_dirty_ &&
        !defender_op_busy_ &&
        ui::MessageDialogWindow::IsInitialized()) {
        auto alive = alive_token_;
        ui::MessageDialogRequest req{};
        req.owner_hwnd = is_visible_ ? GetHwnd() : nullptr;
        req.tone = ui::MessageDialogTone::Warning;
        req.title = std::wstring(TrZhEn(L"有未应用的防护设置", L"Unapplied protection settings"));
        req.message = std::wstring(TrZhEn(
            L"「防护设置」中有尚未应用的更改，关闭前是否立即应用（需要管理员权限）？",
            L"You have unapplied changes in Protection settings. Apply them before closing (requires administrator permission)?"));
        req.buttons.push_back(ui::MessageDialogButton{
            1, std::wstring(TrZhEn(L"应用并关闭", L"Apply & close")), ui::MessageDialogButtonStyle::Primary});
        req.buttons.push_back(ui::MessageDialogButton{
            2, std::wstring(TrZhEn(L"放弃并关闭", L"Discard & close")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            3, std::wstring(TrZhEn(L"取消", L"Cancel")), ui::MessageDialogButtonStyle::Secondary});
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
            ApplyDefenderPrefsBatchAsync([this]() {
                HideDialog(true);
            });
            return;
        }
        if (mr.button_id == 2) {
            SyncDefenderPrefsDraftFromSnapshot();
            HideDialog(true);
            return;
        }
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
            1, std::wstring(TrZhEn(L"应用并关闭", L"Apply & close")), ui::MessageDialogButtonStyle::Primary});
        req.buttons.push_back(ui::MessageDialogButton{
            2, std::wstring(TrZhEn(L"放弃并关闭", L"Discard & close")), ui::MessageDialogButtonStyle::Secondary});
        req.buttons.push_back(ui::MessageDialogButton{
            3, std::wstring(TrZhEn(L"取消", L"Cancel")), ui::MessageDialogButtonStyle::Secondary});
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

} // namespace liteshell::modules
