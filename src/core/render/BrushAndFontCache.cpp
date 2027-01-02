#include "os/pch.h"
#include "core/render/BrushAndFontCache.h"

namespace liteshell::core {

using Microsoft::WRL::ComPtr;

namespace {

[[nodiscard]] D2D1_COLOR_F ToD2DColor(const ColorRgba& c) noexcept {
    return D2D1::ColorF(c.r, c.g, c.b, c.a);
}

[[nodiscard]] ColorRgba LightenColor(const ColorRgba& c, float factor) noexcept {
    return ColorRgba{
        std::clamp(c.r + (1.0f - c.r) * factor, 0.0f, 1.0f),
        std::clamp(c.g + (1.0f - c.g) * factor, 0.0f, 1.0f),
        std::clamp(c.b + (1.0f - c.b) * factor, 0.0f, 1.0f),
        c.a,
    };
}

[[nodiscard]] ColorRgba DarkenColor(const ColorRgba& c, float factor) noexcept {
    return ColorRgba{
        std::clamp(c.r * (1.0f - factor), 0.0f, 1.0f),
        std::clamp(c.g * (1.0f - factor), 0.0f, 1.0f),
        std::clamp(c.b * (1.0f - factor), 0.0f, 1.0f),
        c.a,
    };
}

// Hue- and saturation-preserving brightness lift (HSV Value scaling, with gentle
// white-blend residual only if the dominant channel already saturates at 1.0).
[[nodiscard]] ColorRgba LiftColorPreservingHue(const ColorRgba& c, float scale) noexcept {
    const float max_ch = (std::max)(c.r, (std::max)(c.g, c.b));
    if (max_ch <= 0.001f) {
        return LightenColor(c, std::clamp((scale - 1.0f) * 0.5f, 0.0f, 1.0f));
    }
    const float clamped_scale = (std::min)(scale, 1.0f / max_ch);
    ColorRgba out{
        std::clamp(c.r * clamped_scale, 0.0f, 1.0f),
        std::clamp(c.g * clamped_scale, 0.0f, 1.0f),
        std::clamp(c.b * clamped_scale, 0.0f, 1.0f),
        c.a,
    };
    if (scale > clamped_scale) {
        const float residual = std::clamp((scale - clamped_scale) * 0.35f, 0.0f, 0.35f);
        out = LightenColor(out, residual);
    }
    return out;
}

[[nodiscard]] uint32_t PackColorKey(const ColorRgba& c) noexcept {
    const auto r = static_cast<uint32_t>(std::clamp(std::lround(c.r * 255.0f), 0L, 255L));
    const auto g = static_cast<uint32_t>(std::clamp(std::lround(c.g * 255.0f), 0L, 255L));
    const auto b = static_cast<uint32_t>(std::clamp(std::lround(c.b * 255.0f), 0L, 255L));
    const auto a = static_cast<uint32_t>(std::clamp(std::lround(c.a * 255.0f), 0L, 255L));
    return (r << 24) | (g << 16) | (b << 8) | a;
}

[[nodiscard]] ColorRgba UnpackColorKey(uint32_t packed) noexcept {
    return ColorRgba::FromBytes(
        static_cast<uint8_t>((packed >> 24) & 0xFFu),
        static_cast<uint8_t>((packed >> 16) & 0xFFu),
        static_cast<uint8_t>((packed >> 8) & 0xFFu),
        static_cast<uint8_t>(packed & 0xFFu));
}

[[nodiscard]] bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towlower(a[i]) != ::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsIconFontFamilyName(
    std::wstring_view family,
    std::wstring_view resolved_icon_family) noexcept {
    return (!resolved_icon_family.empty() && EqualsIgnoreCaseWide(family, resolved_icon_family)) ||
           EqualsIgnoreCaseWide(family, L"Segoe Fluent Icons") ||
           EqualsIgnoreCaseWide(family, L"Segoe MDL2 Assets") ||
           EqualsIgnoreCaseWide(family, L"Segoe UI Symbol");
}

[[nodiscard]] float SanitizeFontSizeDip(float size_dip, float fallback = 14.0f) noexcept {
    if (!std::isfinite(size_dip)) {
        return fallback;
    }
    return std::clamp(size_dip, 6.0f, 128.0f);
}

[[nodiscard]] uint64_t ComputeTextFormatHash(
    std::wstring_view font_family,
    float font_size_dip,
    DWRITE_FONT_WEIGHT weight,
    DWRITE_FONT_STYLE style,
    DWRITE_TEXT_ALIGNMENT text_align,
    DWRITE_PARAGRAPH_ALIGNMENT para_align,
    DWRITE_WORD_WRAPPING wrapping) noexcept {
    uint64_t hash = HashFnv1a64(font_family);
    const float safe_size = SanitizeFontSizeDip(font_size_dip);
    const auto size_centi = static_cast<uint32_t>(std::lround(safe_size * 100.0f));
    hash ^= static_cast<uint64_t>(size_centi);
    hash *= kFnv1aPrime64;
    hash ^= static_cast<uint64_t>(weight);
    hash *= kFnv1aPrime64;
    hash ^= static_cast<uint64_t>(style);
    hash *= kFnv1aPrime64;
    hash ^= static_cast<uint64_t>(text_align);
    hash *= kFnv1aPrime64;
    hash ^= static_cast<uint64_t>(para_align);
    hash *= kFnv1aPrime64;
    hash ^= static_cast<uint64_t>(wrapping);
    hash *= kFnv1aPrime64;
    return hash;
}

[[nodiscard]] ComPtr<IDWriteTextFormat> CreateDWriteFormatInternal(
    IDWriteFactory* dwrite,
    const std::wstring& family,
    float size_dip,
    DWRITE_FONT_WEIGHT weight,
    DWRITE_FONT_STYLE style,
    DWRITE_TEXT_ALIGNMENT text_align,
    DWRITE_PARAGRAPH_ALIGNMENT para_align,
    DWRITE_WORD_WRAPPING wrapping,
    IDWriteFontFallback* cjk_fallback = nullptr) {
    if (dwrite == nullptr) {
        return nullptr;
    }

    ComPtr<IDWriteTextFormat> format;
    const float clamped_size = SanitizeFontSizeDip(size_dip);
    const wchar_t* locale_name = ToWideLocaleName(I18n::GetLanguage());

    HRESULT hr = dwrite->CreateTextFormat(
        family.empty() ? L"Segoe UI" : family.c_str(),
        nullptr,
        weight,
        style,
        DWRITE_FONT_STRETCH_NORMAL,
        clamped_size,
        locale_name,
        &format);
    if (FAILED(hr) || !format) {
        hr = dwrite->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            weight,
            style,
            DWRITE_FONT_STRETCH_NORMAL,
            clamped_size,
            locale_name,
            &format);
        if (FAILED(hr) || !format) {
            return nullptr;
        }
    }

    if (cjk_fallback != nullptr) {
        ComPtr<IDWriteTextFormat1> format1;
        if (SUCCEEDED(format.As(&format1)) && format1) {
            (void)format1->SetFontFallback(cjk_fallback);
        }
    }

    (void)format->SetTextAlignment(text_align);
    (void)format->SetParagraphAlignment(para_align);
    (void)format->SetWordWrapping(wrapping);
    return format;
}

} // namespace

BrushAndFontCache::BrushAndFontCache() = default;

BrushAndFontCache::~BrushAndFontCache() {
    Shutdown();
}

bool BrushAndFontCache::Initialize(RenderEngine* render_engine, ThemeManager* theme_manager) {
    Shutdown();

    if (render_engine == nullptr || !render_engine->IsInitialized()) {
        return false;
    }

    render_engine_ = render_engine;
    theme_manager_ = theme_manager;

    const ResolvedTheme initial_theme =
        (theme_manager_ != nullptr) ? theme_manager_->GetResolvedTheme() : ResolvedTheme{};

    {
        std::unique_lock lock(cache_mutex_);
        active_theme_ = initial_theme;
        ComputeRoleColors(active_theme_, role_colors_);
        if (!RebuildSemanticTextFormats(active_theme_)) {
            render_engine_ = nullptr;
            theme_manager_ = nullptr;
            return false;
        }
    }

    if (!RecreateDeviceResources()) {
        render_engine_ = nullptr;
        theme_manager_ = nullptr;
        return false;
    }

    recovery_listener_id_ = render_engine_->AddDeviceRecoveredListener(
        [this](uint64_t /*generation_id*/) {
            (void)this->RecreateDeviceResources();
        });

    if (theme_manager_ != nullptr) {
        theme_manager_->SetBrushUpdateCallback([this](const ResolvedTheme& updated_theme) {
            this->UpdateFromTheme(updated_theme);
        });
    }

    initialized_.store(true, std::memory_order_release);
    return true;
}

void BrushAndFontCache::Shutdown() noexcept {
    initialized_.store(false, std::memory_order_release);

    if (theme_manager_ != nullptr) {
        theme_manager_->SetBrushUpdateCallback(nullptr);
        theme_manager_ = nullptr;
    }

    if (render_engine_ != nullptr && recovery_listener_id_ != 0) {
        render_engine_->RemoveDeviceRecoveredListener(recovery_listener_id_);
        recovery_listener_id_ = 0;
    }
    render_engine_ = nullptr;

    std::unique_lock lock(cache_mutex_);
    for (auto& brush : semantic_brushes_) {
        brush.Reset();
    }
    custom_solid_brushes_.clear();
    previous_solid_brushes_.clear();
    for (auto& fmt : semantic_formats_) {
        fmt.Reset();
    }
    for (auto& fmt : previous_semantic_formats_) {
        fmt.Reset();
    }
    custom_formats_.clear();
    previous_formats_.clear();
    retired_formats_.clear();
    text_layout_lru_.clear();
    text_layout_cache_.clear();
    single_line_width_lru_.clear();
    single_line_width_cache_.clear();
    cjk_font_fallback_.Reset();
    battery_bolt_geometry_.Reset();
    battery_bolt_cutout_geometry_.Reset();
    round_cap_stroke_style_.Reset();
    for (auto& geom : custom_vector_geometries_) {
        geom.Reset();
    }
    launcher_search_gradient_brush_.Reset();
    launcher_search_gradient_accent_key_ = 0;
    corner_disk_cache_.clear();
}

void BrushAndFontCache::ComputeRoleColors(
    const ResolvedTheme& theme,
    std::array<ColorRgba, static_cast<size_t>(ThemeBrushRole::Count)>& out_colors) const noexcept {
    const ThemePalette& pal = theme.palette;
    const ColorRgba accent = theme.accent_color;
    const ColorRgba accent_light = (theme.accent_light.a > 0.01f)
        ? theme.accent_light
        : LightenColor(accent, 0.22f);
    const ColorRgba accent_dark = (theme.accent_dark.a > 0.01f)
        ? theme.accent_dark
        : DarkenColor(accent, 0.22f);

    if (ThemeManager::IsGlassStyleActive(theme)) {
        // Preset 1 ("blur"): Translucent frosted-glass semantic surfaces
        ColorRgba bg_primary = ThemeManager::ResolveWindowSurfaceTint(
            theme,
            ShellSurfaceKind::Flyout,
            /*backdrop_succeeded=*/true,
            /*elevated_flyout=*/false);
        bg_primary.a = (std::min)(bg_primary.a, theme.is_dark_mode ? 0.16f : 0.18f);
        out_colors[static_cast<size_t>(ThemeBrushRole::BgPrimary)] = bg_primary;

        if (theme.is_dark_mode) {
            out_colors[static_cast<size_t>(ThemeBrushRole::BgSurface)] = ColorRgba{0.165f, 0.165f, 0.180f, 0.24f};
            out_colors[static_cast<size_t>(ThemeBrushRole::BgElevated)] = ColorRgba{0.173f, 0.173f, 0.188f, 0.34f};
        } else {
            out_colors[static_cast<size_t>(ThemeBrushRole::BgSurface)] = ColorRgba{1.0f, 1.0f, 1.0f, 0.36f};
            out_colors[static_cast<size_t>(ThemeBrushRole::BgElevated)] = ColorRgba{0.976f, 0.976f, 0.984f, 0.48f};
        }
    } else {
        // Preset 2 ("win11") & solid fallback: Crisp opaque Fluent 2 layered surfaces
        // (BgPrimary = Explorer content canvas, BgSurface = Active Tab + Address Bar / Standard Buttons,
        //  BgElevated = Breadcrumb/Search wells & elevated cards)
        if (theme.is_dark_mode) {
            out_colors[static_cast<size_t>(ThemeBrushRole::BgPrimary)] = ColorRgba::FromHex("#191919");
            out_colors[static_cast<size_t>(ThemeBrushRole::BgSurface)] = ColorRgba::FromHex("#2C2C2C");
            out_colors[static_cast<size_t>(ThemeBrushRole::BgElevated)] = ColorRgba::FromHex("#353535");
        } else {
            out_colors[static_cast<size_t>(ThemeBrushRole::BgPrimary)] = ColorRgba::FromHex("#FFFFFF");
            out_colors[static_cast<size_t>(ThemeBrushRole::BgSurface)] = ColorRgba::FromHex("#F8F8F8");
            out_colors[static_cast<size_t>(ThemeBrushRole::BgElevated)] = ColorRgba::FromHex("#FDFDFD");
        }
    }
    out_colors[static_cast<size_t>(ThemeBrushRole::TextPrimary)] = pal.text_primary;
    out_colors[static_cast<size_t>(ThemeBrushRole::TextSecondary)] = pal.text_secondary;
    out_colors[static_cast<size_t>(ThemeBrushRole::TextDisabled)] = pal.text_secondary.WithAlpha(0.45f);
    out_colors[static_cast<size_t>(ThemeBrushRole::BorderSubtle)] = pal.border_subtle;
    out_colors[static_cast<size_t>(ThemeBrushRole::BorderFocus)] =
        theme.is_dark_mode ? accent_light : accent;
    out_colors[static_cast<size_t>(ThemeBrushRole::Accent)] = accent;
    out_colors[static_cast<size_t>(ThemeBrushRole::AccentLight)] = accent_light;
    out_colors[static_cast<size_t>(ThemeBrushRole::AccentDark)] = accent_dark;
    out_colors[static_cast<size_t>(ThemeBrushRole::AccentSubtle)] = accent.WithAlpha(0.20f);

    // Compute readable foreground on top of accent button fill
    const float luminance = 0.2126f * accent.r + 0.7152f * accent.g + 0.0722f * accent.b;
    out_colors[static_cast<size_t>(ThemeBrushRole::AccentText)] =
        (luminance > 0.58f) ? ColorRgba{0.08f, 0.08f, 0.08f, 1.0f} : ColorRgba{1.0f, 1.0f, 1.0f, 1.0f};
    out_colors[static_cast<size_t>(ThemeBrushRole::AccentTextFill)] =
        (theme.accent_text_fill.a > 0.01f)
            ? theme.accent_text_fill
            : (theme.is_dark_mode ? accent_light : accent_dark);

    out_colors[static_cast<size_t>(ThemeBrushRole::Danger)] = pal.danger_color;
    out_colors[static_cast<size_t>(ThemeBrushRole::Warning)] = pal.warning_color;
    out_colors[static_cast<size_t>(ThemeBrushRole::Success)] = pal.success_color;
    out_colors[static_cast<size_t>(ThemeBrushRole::WallpaperFallback)] = theme.fallback_solid_color;

    if (theme.is_dark_mode) {
        out_colors[static_cast<size_t>(ThemeBrushRole::HoverOverlay)] = ColorRgba{1.0f, 1.0f, 1.0f, 0.07f};
        out_colors[static_cast<size_t>(ThemeBrushRole::PressedOverlay)] = ColorRgba{1.0f, 1.0f, 1.0f, 0.12f};
    } else {
        out_colors[static_cast<size_t>(ThemeBrushRole::HoverOverlay)] = ColorRgba{0.0f, 0.0f, 0.0f, 0.05f};
        out_colors[static_cast<size_t>(ThemeBrushRole::PressedOverlay)] = ColorRgba{0.0f, 0.0f, 0.0f, 0.09f};
    }
    out_colors[static_cast<size_t>(ThemeBrushRole::SelectionFill)] = accent.WithAlpha(0.28f);
    out_colors[static_cast<size_t>(ThemeBrushRole::Transparent)] = ColorRgba{0.0f, 0.0f, 0.0f, 0.0f};
    out_colors[static_cast<size_t>(ThemeBrushRole::White)] = ColorRgba{1.0f, 1.0f, 1.0f, 1.0f};
    out_colors[static_cast<size_t>(ThemeBrushRole::Black)] = ColorRgba{0.0f, 0.0f, 0.0f, 1.0f};
}

void BrushAndFontCache::RetireAllCachedTextFormatsLocked() {
    previous_semantic_formats_ = semantic_formats_;
    retired_formats_.clear();
    retired_formats_.reserve(custom_formats_.size() + previous_formats_.size());
    for (auto& [key, fmt] : custom_formats_) {
        (void)key;
        if (fmt) {
            retired_formats_.push_back(std::move(fmt));
        }
    }
    custom_formats_.clear();
    for (auto& [key, fmt] : previous_formats_) {
        (void)key;
        if (fmt) {
            retired_formats_.push_back(std::move(fmt));
        }
    }
    previous_formats_.clear();
    text_layout_lru_.clear();
    text_layout_cache_.clear();
    single_line_width_lru_.clear();
    single_line_width_cache_.clear();
}

void BrushAndFontCache::UpdateFromTheme(const ResolvedTheme& theme) {
    std::unique_lock lock(cache_mutex_);

    const bool typography_changed =
        active_theme_.font_family != theme.font_family ||
        active_theme_.cjk_fallback_font != theme.cjk_fallback_font ||
        active_theme_.icon_font_family != theme.icon_font_family ||
        std::fabs(active_theme_.base_font_size_dip - theme.base_font_size_dip) > 0.01f;

    active_theme_ = theme;
    ComputeRoleColors(active_theme_, role_colors_);

    // Update all semantic brushes IN-PLACE so existing pointers held by views immediately reflect new colors.
    for (size_t i = 0; i < semantic_brushes_.size(); ++i) {
        if (semantic_brushes_[i]) {
            semantic_brushes_[i]->SetColor(ToD2DColor(role_colors_[i]));
        }
    }

    if (!custom_solid_brushes_.empty()) {
        previous_solid_brushes_ = std::move(custom_solid_brushes_);
        custom_solid_brushes_.clear();
    } else {
        previous_solid_brushes_.clear();
    }
    launcher_search_gradient_brush_.Reset();
    launcher_search_gradient_accent_key_ = 0;

    if (typography_changed) {
        RetireAllCachedTextFormatsLocked();
        (void)RebuildSemanticTextFormats(active_theme_);
        typography_generation_.fetch_add(1, std::memory_order_acq_rel);
    }
}

void BrushAndFontCache::RefreshForLanguageChange() {
    if (!initialized_.load(std::memory_order_acquire)) {
        return;
    }
    const Language current_lang = I18n::GetLanguage();
    std::unique_lock lock(cache_mutex_);
    if (active_language_ == current_lang) {
        return;
    }
    RetireAllCachedTextFormatsLocked();
    (void)RebuildSemanticTextFormats(active_theme_);
    typography_generation_.fetch_add(1, std::memory_order_acq_rel);
}

bool BrushAndFontCache::RecreateDeviceResources() {
    if (render_engine_ == nullptr || !render_engine_->IsInitialized()) {
        return false;
    }

    std::unique_lock lock(cache_mutex_);
    auto device_lock = render_engine_->AcquireDeviceLock();

    ID2D1DeviceContext* shared_ctx = device_lock.GetSharedD2DContext();
    if (shared_ctx == nullptr) {
        return false;
    }

    for (size_t i = 0; i < semantic_brushes_.size(); ++i) {
        semantic_brushes_[i].Reset();
        const HRESULT hr = shared_ctx->CreateSolidColorBrush(
            ToD2DColor(role_colors_[i]),
            &semantic_brushes_[i]);
        if (FAILED(hr) || !semantic_brushes_[i]) {
            return false;
        }
    }

    // Recreate active custom cached brushes on the new D2D device context; drop retired generation.
    previous_solid_brushes_.clear();
    for (auto& [packed_key, brush_ptr] : custom_solid_brushes_) {
        brush_ptr.Reset();
        const ColorRgba color = UnpackColorKey(packed_key);
        (void)shared_ctx->CreateSolidColorBrush(ToD2DColor(color), &brush_ptr);
    }
    launcher_search_gradient_brush_.Reset();
    launcher_search_gradient_accent_key_ = 0;
    corner_disk_cache_.clear();

    return true;
}

std::wstring BrushAndFontCache::ResolveInstalledPrimaryFontFamily(
    std::wstring_view preferred_family) const {
    if (render_engine_ == nullptr || render_engine_->GetDWriteFactoryBase() == nullptr) {
        return std::wstring(preferred_family.empty() ? L"Segoe UI" : preferred_family);
    }

    IDWriteFactory* dwrite = render_engine_->GetDWriteFactoryBase();
    ComPtr<IDWriteFontCollection> collection;
    if (FAILED(dwrite->GetSystemFontCollection(&collection, FALSE)) || !collection) {
        return std::wstring(preferred_family.empty() ? L"Segoe UI" : preferred_family);
    }

    auto has_font = [&](const wchar_t* name) noexcept -> bool {
        if (name == nullptr || *name == L'\0') {
            return false;
        }
        UINT32 index = 0;
        BOOL exists = FALSE;
        return SUCCEEDED(collection->FindFamilyName(name, &index, &exists)) && exists != FALSE;
    };

    const std::wstring preferred(preferred_family);
    if (!preferred.empty() && has_font(preferred.c_str())) {
        return preferred;
    }
    if (has_font(L"Segoe UI Variable Text")) {
        return L"Segoe UI Variable Text";
    }
    return L"Segoe UI";
}

std::wstring BrushAndFontCache::ResolveInstalledIconFontFamily(std::wstring_view preferred_family) const {
    if (render_engine_ == nullptr || render_engine_->GetDWriteFactoryBase() == nullptr) {
        return std::wstring(preferred_family.empty() ? L"Segoe Fluent Icons" : preferred_family);
    }

    IDWriteFactory* dwrite = render_engine_->GetDWriteFactoryBase();
    ComPtr<IDWriteFontCollection> collection;
    if (FAILED(dwrite->GetSystemFontCollection(&collection, FALSE)) || !collection) {
        return std::wstring(preferred_family.empty() ? L"Segoe Fluent Icons" : preferred_family);
    }

    auto has_font = [&](const wchar_t* name) noexcept -> bool {
        if (name == nullptr || *name == L'\0') {
            return false;
        }
        UINT32 index = 0;
        BOOL exists = FALSE;
        return SUCCEEDED(collection->FindFamilyName(name, &index, &exists)) && exists != FALSE;
    };

    const std::wstring preferred(preferred_family);
    if (!preferred.empty() && has_font(preferred.c_str())) {
        return preferred;
    }
    if (has_font(L"Segoe Fluent Icons")) {
        return L"Segoe Fluent Icons";
    }
    if (has_font(L"Segoe MDL2 Assets")) {
        return L"Segoe MDL2 Assets";
    }
    return L"Segoe UI Symbol";
}

ComPtr<IDWriteFontFallback> BrushAndFontCache::BuildCjkFontFallback(
    std::wstring_view preferred_cjk_family) const {
    if (render_engine_ == nullptr || render_engine_->GetDWriteFactory() == nullptr) {
        return nullptr;
    }

    IDWriteFactory3* dwrite3 = render_engine_->GetDWriteFactory();
    ComPtr<IDWriteFontFallbackBuilder> builder;
    if (FAILED(dwrite3->CreateFontFallbackBuilder(&builder)) || !builder) {
        return nullptr;
    }

    std::vector<std::wstring> candidate_families;
    auto push_unique = [&](std::wstring_view name) {
        if (name.empty()) {
            return;
        }
        for (const auto& existing : candidate_families) {
            if (EqualsIgnoreCaseWide(existing, name)) {
                return;
            }
        }
        candidate_families.emplace_back(name);
    };

    const bool prefer_trad_cjk =
        (I18n::GetLanguage() == Language::ZhTW) &&
        (preferred_cjk_family.empty() || EqualsIgnoreCaseWide(preferred_cjk_family, L"Microsoft YaHei UI"));
    if (prefer_trad_cjk) {
        push_unique(L"Microsoft JhengHei UI");
        push_unique(L"Microsoft JhengHei");
    }
    push_unique(preferred_cjk_family);
    if (I18n::GetLanguage() == Language::ZhTW) {
        push_unique(L"Microsoft JhengHei UI");
        push_unique(L"Microsoft JhengHei");
    }
    push_unique(L"Microsoft YaHei UI");
    push_unique(L"Microsoft YaHei");
    push_unique(L"SimSun");

    std::vector<const wchar_t*> family_ptrs;
    family_ptrs.reserve(candidate_families.size());
    for (const auto& fam : candidate_families) {
        family_ptrs.push_back(fam.c_str());
    }

    // Complete CJK Ideographs, Radicals, Punctuation, Extensions A..F & Fullwidth blocks.
    static constexpr DWRITE_UNICODE_RANGE kCjkRanges[] = {
        {0x2E80u, 0x2FD5u},
        {0x3000u, 0x303Fu},
        {0x3400u, 0x4DBFu},
        {0x4E00u, 0x9FFFu},
        {0xF900u, 0xFAFFu},
        {0xFE30u, 0xFE4Fu},
        {0xFF00u, 0xFFEFu},
        {0x20000u, 0x2FA1Fu},
    };

    if (!family_ptrs.empty()) {
        (void)builder->AddMapping(
            kCjkRanges,
            static_cast<UINT32>(std::size(kCjkRanges)),
            family_ptrs.data(),
            static_cast<UINT32>(family_ptrs.size()));
    }

    // Chain OS system fallback after preferred CJK families for Emoji, math & non-CJK scripts.
    ComPtr<IDWriteFontFallback> sys_fallback;
    if (SUCCEEDED(dwrite3->GetSystemFontFallback(&sys_fallback)) && sys_fallback) {
        (void)builder->AddMappings(sys_fallback.Get());
    }

    ComPtr<IDWriteFontFallback> fallback;
    if (FAILED(builder->CreateFontFallback(&fallback))) {
        return nullptr;
    }
    return fallback;
}

bool BrushAndFontCache::RebuildSemanticTextFormats(const ResolvedTheme& theme) {
    if (render_engine_ == nullptr || render_engine_->GetDWriteFactoryBase() == nullptr) {
        return false;
    }

    IDWriteFactory* dwrite = render_engine_->GetDWriteFactoryBase();
    active_language_ = I18n::GetLanguage();
    resolved_primary_font_family_ = ResolveInstalledPrimaryFontFamily(theme.font_family);
    resolved_icon_font_family_ = ResolveInstalledIconFontFamily(theme.icon_font_family);
    cjk_font_fallback_ = BuildCjkFontFallback(theme.cjk_fallback_font);

    const std::wstring& primary_font = resolved_primary_font_family_;
    const float base = SanitizeFontSizeDip(theme.base_font_size_dip, 14.0f);
    const float clamped_base = std::clamp(base, 10.0f, 32.0f);
    IDWriteFontFallback* cjk_fb = cjk_font_fallback_.Get();

    semantic_formats_[static_cast<size_t>(TextFormatRole::Caption)] = CreateDWriteFormatInternal(
        dwrite,
        primary_font,
        (std::max)(10.0f, clamped_base - 2.0f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        cjk_fb);

    semantic_formats_[static_cast<size_t>(TextFormatRole::Body)] = CreateDWriteFormatInternal(
        dwrite,
        primary_font,
        clamped_base,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        cjk_fb);

    semantic_formats_[static_cast<size_t>(TextFormatRole::BodyStrong)] = CreateDWriteFormatInternal(
        dwrite,
        primary_font,
        clamped_base,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        cjk_fb);

    semantic_formats_[static_cast<size_t>(TextFormatRole::Subtitle)] = CreateDWriteFormatInternal(
        dwrite,
        primary_font,
        clamped_base + 2.0f,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        cjk_fb);

    semantic_formats_[static_cast<size_t>(TextFormatRole::Title)] = CreateDWriteFormatInternal(
        dwrite,
        primary_font,
        clamped_base + 6.0f,
        DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        cjk_fb);

    semantic_formats_[static_cast<size_t>(TextFormatRole::Header)] = CreateDWriteFormatInternal(
        dwrite,
        primary_font,
        clamped_base + 10.0f,
        DWRITE_FONT_WEIGHT_BOLD,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        cjk_fb);

    semantic_formats_[static_cast<size_t>(TextFormatRole::Monospace)] = CreateDWriteFormatInternal(
        dwrite,
        L"Consolas",
        (std::max)(10.0f, clamped_base - 1.0f),
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        cjk_fb);

    semantic_formats_[static_cast<size_t>(TextFormatRole::IconSmall)] = CreateDWriteFormatInternal(
        dwrite,
        resolved_icon_font_family_,
        12.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        nullptr);

    semantic_formats_[static_cast<size_t>(TextFormatRole::IconRegular)] = CreateDWriteFormatInternal(
        dwrite,
        resolved_icon_font_family_,
        16.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        nullptr);

    semantic_formats_[static_cast<size_t>(TextFormatRole::IconMedium)] = CreateDWriteFormatInternal(
        dwrite,
        resolved_icon_font_family_,
        20.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        nullptr);

    semantic_formats_[static_cast<size_t>(TextFormatRole::IconLarge)] = CreateDWriteFormatInternal(
        dwrite,
        resolved_icon_font_family_,
        24.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP,
        nullptr);

    for (const auto& fmt : semantic_formats_) {
        if (!fmt) {
            return false;
        }
    }
    return true;
}

ID2D1SolidColorBrush* BrushAndFontCache::GetBrush(ThemeBrushRole role) const noexcept {
    const auto index = static_cast<size_t>(role);
    if (index >= semantic_brushes_.size()) {
        return nullptr;
    }
    std::shared_lock lock(cache_mutex_);
    return semantic_brushes_[index].Get();
}

ColorRgba BrushAndFontCache::GetBrushColor(ThemeBrushRole role) const noexcept {
    const auto index = static_cast<size_t>(role);
    if (index >= role_colors_.size()) {
        return {};
    }
    std::shared_lock lock(cache_mutex_);
    return role_colors_[index];
}

ID2D1SolidColorBrush* BrushAndFontCache::GetOrCreateSolidBrush(const ColorRgba& color) {
    const uint32_t key = PackColorKey(color);
    bool may_exist_in_previous = false;
    {
        std::shared_lock lock(cache_mutex_);
        auto it = custom_solid_brushes_.find(key);
        if (it != custom_solid_brushes_.end() && it->second) {
            return it->second.Get();
        }
        may_exist_in_previous = (previous_solid_brushes_.find(key) != previous_solid_brushes_.end());
    }

    auto promote_or_find_locked = [this, key]() -> ID2D1SolidColorBrush* {
        if (auto it = custom_solid_brushes_.find(key);
            it != custom_solid_brushes_.end() && it->second) {
            return it->second.Get();
        }
        if (auto prev_it = previous_solid_brushes_.find(key);
            prev_it != previous_solid_brushes_.end() && prev_it->second) {
            ComPtr<ID2D1SolidColorBrush> promoted = std::move(prev_it->second);
            previous_solid_brushes_.erase(prev_it);
            if (custom_solid_brushes_.size() >= kMaxCustomSolidBrushes) {
                previous_solid_brushes_ = std::move(custom_solid_brushes_);
                custom_solid_brushes_.clear();
            }
            auto [ins_it, inserted] = custom_solid_brushes_.emplace(key, std::move(promoted));
            return ins_it->second.Get();
        }
        return nullptr;
    };

    if (may_exist_in_previous) {
        std::unique_lock lock(cache_mutex_);
        if (ID2D1SolidColorBrush* existing = promote_or_find_locked()) {
            return existing;
        }
    }

    if (render_engine_ == nullptr) {
        return nullptr;
    }

    ComPtr<ID2D1SolidColorBrush> new_brush;
    {
        auto device_lock = render_engine_->AcquireDeviceLock();
        ID2D1DeviceContext* shared_ctx = device_lock.GetSharedD2DContext();
        if (shared_ctx == nullptr) {
            return nullptr;
        }
        if (FAILED(shared_ctx->CreateSolidColorBrush(ToD2DColor(color), &new_brush)) || !new_brush) {
            return nullptr;
        }
    }

    std::unique_lock lock(cache_mutex_);
    if (ID2D1SolidColorBrush* existing = promote_or_find_locked()) {
        return existing;
    }
    if (custom_solid_brushes_.size() >= kMaxCustomSolidBrushes) {
        previous_solid_brushes_ = std::move(custom_solid_brushes_);
        custom_solid_brushes_.clear();
    }
    auto [it, inserted] = custom_solid_brushes_.emplace(key, std::move(new_brush));
    return it->second.Get();
}

ComPtr<ID2D1LinearGradientBrush> BrushAndFontCache::CreateLinearGradientBrush(
    const PointF& start_point,
    const PointF& end_point,
    const ColorRgba& start_color,
    const ColorRgba& end_color) const {
    if (render_engine_ == nullptr) {
        return nullptr;
    }

    auto device_lock = render_engine_->AcquireDeviceLock();
    ID2D1DeviceContext* shared_ctx = device_lock.GetSharedD2DContext();
    if (shared_ctx == nullptr) {
        return nullptr;
    }

    const D2D1_GRADIENT_STOP stops[2] = {
        {0.0f, ToD2DColor(start_color)},
        {1.0f, ToD2DColor(end_color)},
    };

    ComPtr<ID2D1GradientStopCollection> stop_collection;
    HRESULT hr = shared_ctx->CreateGradientStopCollection(
        stops,
        2,
        D2D1_GAMMA_2_2,
        D2D1_EXTEND_MODE_CLAMP,
        &stop_collection);
    if (FAILED(hr) || !stop_collection) {
        return nullptr;
    }

    ComPtr<ID2D1LinearGradientBrush> gradient_brush;
    hr = shared_ctx->CreateLinearGradientBrush(
        D2D1::LinearGradientBrushProperties(
            D2D1::Point2F(start_point.x, start_point.y),
            D2D1::Point2F(end_point.x, end_point.y)),
        stop_collection.Get(),
        &gradient_brush);
    if (FAILED(hr)) {
        return nullptr;
    }
    return gradient_brush;
}

IDWriteTextFormat* BrushAndFontCache::GetTextFormat(TextFormatRole role) const noexcept {
    const auto index = static_cast<size_t>(role);
    if (index >= semantic_formats_.size()) {
        return nullptr;
    }
    std::shared_lock lock(cache_mutex_);
    return semantic_formats_[index].Get();
}

std::wstring BrushAndFontCache::GetResolvedIconFontFamily() const {
    std::shared_lock lock(cache_mutex_);
    return resolved_icon_font_family_;
}

ComPtr<IDWriteFontFallback> BrushAndFontCache::GetCjkFontFallback() const noexcept {
    std::shared_lock lock(cache_mutex_);
    return cjk_font_fallback_;
}

IDWriteTextFormat* BrushAndFontCache::GetOrCreateTextFormat(
    std::wstring_view font_family,
    float font_size_dip,
    DWRITE_FONT_WEIGHT weight,
    DWRITE_FONT_STYLE style,
    DWRITE_TEXT_ALIGNMENT text_align,
    DWRITE_PARAGRAPH_ALIGNMENT para_align,
    DWRITE_WORD_WRAPPING wrapping) {
    std::wstring effective_family(font_family);
    ComPtr<IDWriteFontFallback> cjk_fb;
    bool use_cjk_fallback = true;
    uint64_t start_generation = 0;
    {
        std::shared_lock lock(cache_mutex_);
        start_generation = typography_generation_.load(std::memory_order_acquire);
        if (effective_family.empty()) {
            effective_family = resolved_primary_font_family_;
        }
        use_cjk_fallback = !IsIconFontFamilyName(effective_family, resolved_icon_font_family_);
        if (use_cjk_fallback) {
            cjk_fb = cjk_font_fallback_;
        }
    }

    const uint64_t key = ComputeTextFormatHash(
        effective_family,
        font_size_dip,
        weight,
        style,
        text_align,
        para_align,
        wrapping);

    bool may_exist_in_previous = false;
    {
        std::shared_lock lock(cache_mutex_);
        auto it = custom_formats_.find(key);
        if (it != custom_formats_.end() && it->second) {
            return it->second.Get();
        }
        may_exist_in_previous = (previous_formats_.find(key) != previous_formats_.end());
    }

    auto promote_or_find_locked = [this, key]() -> IDWriteTextFormat* {
        if (auto it = custom_formats_.find(key);
            it != custom_formats_.end() && it->second) {
            return it->second.Get();
        }
        if (auto prev_it = previous_formats_.find(key);
            prev_it != previous_formats_.end() && prev_it->second) {
            ComPtr<IDWriteTextFormat> promoted = std::move(prev_it->second);
            previous_formats_.erase(prev_it);
            if (custom_formats_.size() >= kMaxCustomTextFormats) {
                previous_formats_ = std::move(custom_formats_);
                custom_formats_.clear();
            }
            auto [ins_it, inserted] = custom_formats_.emplace(key, std::move(promoted));
            return ins_it->second.Get();
        }
        return nullptr;
    };

    if (may_exist_in_previous) {
        std::unique_lock lock(cache_mutex_);
        if (IDWriteTextFormat* existing = promote_or_find_locked()) {
            return existing;
        }
    }

    if (render_engine_ == nullptr) {
        return nullptr;
    }

    ComPtr<IDWriteTextFormat> format = CreateDWriteFormatInternal(
        render_engine_->GetDWriteFactoryBase(),
        effective_family,
        font_size_dip,
        weight,
        style,
        text_align,
        para_align,
        wrapping,
        use_cjk_fallback ? cjk_fb.Get() : nullptr);
    if (!format) {
        return nullptr;
    }

    std::unique_lock lock(cache_mutex_);
    if (typography_generation_.load(std::memory_order_acquire) != start_generation) {
        retired_formats_.push_back(std::move(format));
        return retired_formats_.back().Get();
    }
    if (IDWriteTextFormat* existing = promote_or_find_locked()) {
        return existing;
    }
    if (custom_formats_.size() >= kMaxCustomTextFormats) {
        previous_formats_ = std::move(custom_formats_);
        custom_formats_.clear();
    }
    auto [it, inserted] = custom_formats_.emplace(key, std::move(format));
    return it->second.Get();
}

IDWriteTextFormat* BrushAndFontCache::GetOrCreateIconFormat(float icon_size_dip) {
    if (std::fabs(icon_size_dip - 12.0f) < 0.05f) {
        return GetTextFormat(TextFormatRole::IconSmall);
    }
    if (std::fabs(icon_size_dip - 16.0f) < 0.05f) {
        return GetTextFormat(TextFormatRole::IconRegular);
    }
    if (std::fabs(icon_size_dip - 20.0f) < 0.05f) {
        return GetTextFormat(TextFormatRole::IconMedium);
    }
    if (std::fabs(icon_size_dip - 24.0f) < 0.05f) {
        return GetTextFormat(TextFormatRole::IconLarge);
    }

    const std::wstring icon_family = GetResolvedIconFontFamily();
    return GetOrCreateTextFormat(
        icon_family,
        icon_size_dip,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
}

ComPtr<IDWriteTextLayout> BrushAndFontCache::CreateTextLayout(
    std::wstring_view text,
    IDWriteTextFormat* format,
    float max_width_dip,
    float max_height_dip,
    bool enable_ellipsis_trimming) const {
    if (render_engine_ == nullptr || format == nullptr) {
        return nullptr;
    }

    IDWriteFactory* dwrite = render_engine_->GetDWriteFactoryBase();
    if (dwrite == nullptr) {
        return nullptr;
    }

    ComPtr<IDWriteTextLayout> layout;
    const HRESULT hr = dwrite->CreateTextLayout(
        text.data(),
        static_cast<UINT32>(text.size()),
        format,
        (std::max)(1.0f, max_width_dip),
        (std::max)(1.0f, max_height_dip),
        &layout);
    if (FAILED(hr) || !layout) {
        return nullptr;
    }

    if (enable_ellipsis_trimming) {
        ComPtr<IDWriteInlineObject> ellipsis_sign;
        if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(format, &ellipsis_sign)) && ellipsis_sign) {
            DWRITE_TRIMMING trimming{};
            trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            (void)layout->SetTrimming(&trimming, ellipsis_sign.Get());
        }
    }

    return layout;
}

ComPtr<IDWriteTextLayout> BrushAndFontCache::CreateTextLayout(
    std::wstring_view text,
    TextFormatRole role,
    float max_width_dip,
    float max_height_dip,
    bool enable_ellipsis_trimming) const {
    return CreateTextLayout(
        text,
        GetTextFormat(role),
        max_width_dip,
        max_height_dip,
        enable_ellipsis_trimming);
}

namespace {

[[nodiscard]] float DefaultFontSizeDipForRole(TextFormatRole role) noexcept {
    switch (role) {
    case TextFormatRole::Caption:
        return 12.0f;
    case TextFormatRole::Body:
    case TextFormatRole::BodyStrong:
        return 14.0f;
    case TextFormatRole::Subtitle:
        return 16.0f;
    case TextFormatRole::Title:
        return 20.0f;
    case TextFormatRole::Header:
        return 24.0f;
    case TextFormatRole::Monospace:
        return 13.0f;
    case TextFormatRole::IconSmall:
        return 12.0f;
    case TextFormatRole::IconRegular:
        return 16.0f;
    case TextFormatRole::IconMedium:
        return 20.0f;
    case TextFormatRole::IconLarge:
        return 24.0f;
    case TextFormatRole::Count:
    default:
        return 14.0f;
    }
}

} // namespace

float BrushAndFontCache::EstimateSingleLineWidthDip(
    std::wstring_view text,
    float font_size_dip) noexcept {
    if (text.empty()) {
        return 0.0f;
    }
    const float safe_size = (std::isfinite(font_size_dip) && font_size_dip > 1.0f)
        ? font_size_dip
        : 14.0f;
    const float scale = safe_size / 14.0f;
    float w = 0.0f;
    for (const wchar_t ch : text) {
        // 0x2E80+ covers CJK, Hangul Syllables (AC00-D7AF), and Fullwidth forms (FF00+);
        // 0x1100-0x11FF covers Hangul Jamo.
        if (ch >= 0x2E80 || (ch >= 0x1100 && ch <= 0x11FF)) {
            w += 14.0f;
        } else if (ch >= 0x80) {
            w += 8.4f;
        } else if (ch == L'W' || ch == L'M' || ch == L'w' || ch == L'm' ||
                   ch == L'@' || ch == L'%') {
            w += 11.2f;
        } else if (ch == L'i' || ch == L'l' || ch == L'I' || ch == L'1' ||
                   ch == L't' || ch == L'f' || ch == L'r' || ch == L'j' ||
                   ch == L' ' || ch == L'.' || ch == L',' || ch == L':' ||
                   ch == L';' || ch == L'\'' || ch == L'"' || ch == L'!' ||
                   ch == L'|' || ch == L'(' || ch == L')' || ch == L'[' ||
                   ch == L']' || ch == L'/' || ch == L'\\') {
            w += 4.6f;
        } else if (ch >= L'A' && ch <= L'Z') {
            w += 9.0f;
        } else {
            w += 7.6f;
        }
    }
    return w * scale;
}

float BrushAndFontCache::EstimateSingleLineWidthDip(
    std::wstring_view text,
    TextFormatRole role) noexcept {
    return EstimateSingleLineWidthDip(text, DefaultFontSizeDipForRole(role));
}

float BrushAndFontCache::MeasureSingleLineWidthDip(
    std::wstring_view text,
    IDWriteTextFormat* format,
    float max_width_dip) const noexcept {
    if (text.empty()) {
        return 0.0f;
    }
    const float fallback_size = (format != nullptr) ? format->GetFontSize() : 14.0f;
    if (format != nullptr) {
        const bool cacheable = (text.size() <= kMaxCachedSingleLineTextLength);
        uint64_t cache_key = 0;
        if (cacheable) {
            cache_key = ComputeFnv1aHash(text.data(), text.size() * sizeof(wchar_t));
            cache_key ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(format));
            cache_key *= kFnv1aPrime64;

            std::unique_lock lock(cache_mutex_);
            auto it = single_line_width_cache_.find(cache_key);
            if (it != single_line_width_cache_.end() &&
                it->second.format.Get() == format &&
                it->second.text == text) {
                single_line_width_lru_.splice(
                    single_line_width_lru_.begin(),
                    single_line_width_lru_,
                    it->second.lru_iterator);
                return it->second.width_dip;
            }
        }

        const float safe_max_w = (std::isfinite(max_width_dip) && max_width_dip >= 1.0f)
            ? (std::max)(8192.0f, max_width_dip)
            : 8192.0f;
        const float safe_max_h = (std::max)(64.0f, fallback_size * 2.0f);
        if (auto layout = CreateTextLayout(
                text,
                format,
                safe_max_w,
                safe_max_h,
                /*enable_ellipsis_trimming=*/false)) {
            if (format->GetWordWrapping() != DWRITE_WORD_WRAPPING_NO_WRAP) {
                (void)layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                const float measured_w = (std::max)(
                    0.0f,
                    (std::max)(metrics.width, metrics.widthIncludingTrailingWhitespace));
                if (cacheable) {
                    try {
                        CachedSingleLineWidthEntry entry{};
                        entry.text.assign(text);
                        entry.format = format;
                        entry.width_dip = measured_w;

                        std::unique_lock lock(cache_mutex_);
                        auto existing = single_line_width_cache_.find(cache_key);
                        if (existing != single_line_width_cache_.end()) {
                            single_line_width_lru_.erase(existing->second.lru_iterator);
                            single_line_width_cache_.erase(existing);
                        }
                        while (single_line_width_cache_.size() >= kMaxCachedSingleLineWidths &&
                               !single_line_width_lru_.empty()) {
                            const uint64_t oldest_key = single_line_width_lru_.back();
                            single_line_width_lru_.pop_back();
                            single_line_width_cache_.erase(oldest_key);
                        }
                        auto [inserted_it, inserted] =
                            single_line_width_cache_.emplace(cache_key, std::move(entry));
                        if (inserted) {
                            try {
                                single_line_width_lru_.push_front(cache_key);
                                inserted_it->second.lru_iterator = single_line_width_lru_.begin();
                            } catch (...) {
                                single_line_width_cache_.erase(inserted_it);
                            }
                        }
                    } catch (...) {
                    }
                }
                return measured_w;
            }
        }
    }
    return EstimateSingleLineWidthDip(text, fallback_size);
}

float BrushAndFontCache::MeasureSingleLineWidthDip(
    std::wstring_view text,
    TextFormatRole role,
    float max_width_dip) const noexcept {
    if (text.empty()) {
        return 0.0f;
    }
    if (IDWriteTextFormat* format = GetTextFormat(role)) {
        return MeasureSingleLineWidthDip(text, format, max_width_dip);
    }
    return EstimateSingleLineWidthDip(text, role);
}

float BrushAndFontCache::MeasureSingleLineWidthDip(
    const BrushAndFontCache* brushes,
    std::wstring_view text,
    TextFormatRole role,
    float max_width_dip) noexcept {
    if (text.empty()) {
        return 0.0f;
    }
    if (brushes != nullptr) {
        return brushes->MeasureSingleLineWidthDip(text, role, max_width_dip);
    }
    return EstimateSingleLineWidthDip(text, role);
}

ComPtr<IDWriteTextLayout> BrushAndFontCache::GetOrCreateTextLayout(
    std::wstring_view text,
    IDWriteTextFormat* format,
    float max_width_dip,
    float max_height_dip,
    bool enable_ellipsis_trimming) {
    if (render_engine_ == nullptr || format == nullptr) {
        return nullptr;
    }

    const float clamped_w = (std::max)(1.0f, max_width_dip);
    const float clamped_h = (std::max)(1.0f, max_height_dip);
    const int32_t quantized_w = static_cast<int32_t>(std::lround(clamped_w * 4.0f));
    const int32_t quantized_h = static_cast<int32_t>(std::lround(clamped_h * 4.0f));

    uint64_t key = ComputeFnv1aHash(text.data(), text.size() * sizeof(wchar_t));
    auto mix_u64 = [&key](uint64_t val) noexcept {
        key ^= val;
        key *= kFnv1aPrime64;
    };
    mix_u64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(format)));
    mix_u64(static_cast<uint64_t>(static_cast<uint32_t>(quantized_w)));
    mix_u64(static_cast<uint64_t>(static_cast<uint32_t>(quantized_h)));
    mix_u64(enable_ellipsis_trimming ? 1ULL : 0ULL);

    {
        std::unique_lock lock(cache_mutex_);
        auto it = text_layout_cache_.find(key);
        if (it != text_layout_cache_.end()) {
            const auto& entry = it->second;
            if (entry.layout &&
                entry.format.Get() == format &&
                entry.quantized_width == quantized_w &&
                entry.quantized_height == quantized_h &&
                entry.enable_ellipsis_trimming == enable_ellipsis_trimming &&
                entry.text == text) {
                text_layout_lru_.splice(text_layout_lru_.begin(), text_layout_lru_, entry.lru_iterator);
                return entry.layout;
            }
        }
    }

    ComPtr<IDWriteTextLayout> created = CreateTextLayout(
        text,
        format,
        static_cast<float>(quantized_w) * 0.25f,
        static_cast<float>(quantized_h) * 0.25f,
        enable_ellipsis_trimming);
    if (!created) {
        return nullptr;
    }

    {
        std::unique_lock lock(cache_mutex_);
        auto existing = text_layout_cache_.find(key);
        if (existing != text_layout_cache_.end()) {
            text_layout_lru_.erase(existing->second.lru_iterator);
            text_layout_cache_.erase(existing);
        }

        while (text_layout_cache_.size() >= kMaxCachedTextLayouts && !text_layout_lru_.empty()) {
            const uint64_t oldest_key = text_layout_lru_.back();
            text_layout_lru_.pop_back();
            text_layout_cache_.erase(oldest_key);
        }

        text_layout_lru_.push_front(key);
        CachedTextLayoutEntry entry{};
        entry.key_hash = key;
        entry.text.assign(text);
        entry.format = format;
        entry.quantized_width = quantized_w;
        entry.quantized_height = quantized_h;
        entry.enable_ellipsis_trimming = enable_ellipsis_trimming;
        entry.layout = created;
        entry.lru_iterator = text_layout_lru_.begin();
        text_layout_cache_.emplace(key, std::move(entry));
    }

    return created;
}

ComPtr<IDWriteTextLayout> BrushAndFontCache::GetOrCreateTextLayout(
    std::wstring_view text,
    TextFormatRole role,
    float max_width_dip,
    float max_height_dip,
    bool enable_ellipsis_trimming) {
    return GetOrCreateTextLayout(
        text,
        GetTextFormat(role),
        max_width_dip,
        max_height_dip,
        enable_ellipsis_trimming);
}

void BrushAndFontCache::ClearTextLayoutCache() noexcept {
    std::list<uint64_t> old_lru;
    std::unordered_map<uint64_t, CachedTextLayoutEntry> old_cache;
    std::list<uint64_t> old_width_lru;
    std::unordered_map<uint64_t, CachedSingleLineWidthEntry> old_width_cache;
    {
        std::unique_lock lock(cache_mutex_);
        old_lru.swap(text_layout_lru_);
        old_cache.swap(text_layout_cache_);
        old_width_lru.swap(single_line_width_lru_);
        old_width_cache.swap(single_line_width_cache_);
    }
}

void BrushAndFontCache::TrimTransientCaches() noexcept {
    std::list<uint64_t> old_lru;
    std::unordered_map<uint64_t, CachedTextLayoutEntry> old_layouts;
    std::list<uint64_t> old_width_lru;
    std::unordered_map<uint64_t, CachedSingleLineWidthEntry> old_width_cache;
    std::unordered_map<uint32_t, ComPtr<ID2D1SolidColorBrush>> old_custom_brushes;
    std::unordered_map<uint32_t, ComPtr<ID2D1SolidColorBrush>> old_prev_brushes;
    std::array<ComPtr<IDWriteTextFormat>, static_cast<size_t>(TextFormatRole::Count)> old_prev_semantic_formats{};
    std::unordered_map<uint64_t, ComPtr<IDWriteTextFormat>> old_prev_formats;
    std::vector<ComPtr<IDWriteTextFormat>> old_retired_formats;
    std::vector<CornerDiskCacheEntry> old_corner_disks;
    {
        std::unique_lock lock(cache_mutex_);
        old_lru.swap(text_layout_lru_);
        old_layouts.swap(text_layout_cache_);
        old_width_lru.swap(single_line_width_lru_);
        old_width_cache.swap(single_line_width_cache_);
        old_custom_brushes.swap(custom_solid_brushes_);
        old_prev_brushes.swap(previous_solid_brushes_);
        old_prev_semantic_formats.swap(previous_semantic_formats_);
        old_prev_formats.swap(previous_formats_);
        old_retired_formats.swap(retired_formats_);
        old_corner_disks.swap(corner_disk_cache_);
    }
}

void BrushAndFontCache::FillRoundedRectZeroCurve(
    ID2D1DeviceContext* dc,
    float scale_factor,
    const D2D1_RECT_F& rect_dip,
    float radius_dip,
    ColorRgba color) noexcept {
    if (dc == nullptr || color.a <= 0.002f ||
        rect_dip.right <= rect_dip.left || rect_dip.bottom <= rect_dip.top) {
        return;
    }

    const float scale = (std::max)(0.5f, scale_factor);
    D2D1_MATRIX_3X2_F tf{};
    dc->GetTransform(&tf);
    const bool pure_translation =
        (std::abs(tf.m11 - 1.0f) < 1e-4f) &&
        (std::abs(tf.m22 - 1.0f) < 1e-4f) &&
        (std::abs(tf.m12) < 1e-4f) &&
        (std::abs(tf.m21) < 1e-4f);
    if (!pure_translation) {
        if (auto* br = GetOrCreateSolidBrush(color)) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rect_dip, radius_dip, radius_dip), br);
        }
        return;
    }

    const int px_l = static_cast<int>(std::lround((rect_dip.left + tf.dx) * scale));
    const int px_t = static_cast<int>(std::lround((rect_dip.top + tf.dy) * scale));
    const int px_r = static_cast<int>(std::lround((rect_dip.right + tf.dx) * scale));
    const int px_b = static_cast<int>(std::lround((rect_dip.bottom + tf.dy) * scale));
    const int px_w = px_r - px_l;
    const int px_h = px_b - px_t;
    if (px_w <= 0 || px_h <= 0) {
        return;
    }

    const float inv_s = 1.0f / scale;
    const float x0 = static_cast<float>(px_l) * inv_s - tf.dx;
    const float y0 = static_cast<float>(px_t) * inv_s - tf.dy;
    const float x1 = static_cast<float>(px_r) * inv_s - tf.dx;
    const float y1 = static_cast<float>(px_b) * inv_s - tf.dy;

    const int max_r_px = (std::min)(px_w, px_h) / 2;
    const int r_px = std::clamp(static_cast<int>(std::lround(radius_dip * scale)), 0, max_r_px);
    if (r_px <= 0) {
        if (auto* br = GetOrCreateSolidBrush(color)) {
            const auto prev_aa = dc->GetAntialiasMode();
            dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            dc->FillRectangle(D2D1::RectF(x0, y0, x1, y1), br);
            dc->SetAntialiasMode(prev_aa);
        }
        return;
    }

    const float cr = std::clamp(color.r, 0.0f, 1.0f);
    const float cg = std::clamp(color.g, 0.0f, 1.0f);
    const float cb = std::clamp(color.b, 0.0f, 1.0f);
    const float ca = std::clamp(color.a, 0.0f, 1.0f);
    const uint32_t ab = static_cast<uint32_t>(std::lround(ca * 255.0f));
    const uint32_t rb = static_cast<uint32_t>(std::lround(cr * ca * 255.0f));
    const uint32_t gb = static_cast<uint32_t>(std::lround(cg * ca * 255.0f));
    const uint32_t bb = static_cast<uint32_t>(std::lround(cb * ca * 255.0f));
    const uint32_t premul_key = (ab << 24) | (rb << 16) | (gb << 8) | bb;

    ComPtr<ID2D1Bitmap1> bmp;
    {
        std::shared_lock lock(cache_mutex_);
        for (const auto& e : corner_disk_cache_) {
            if (e.r_px == static_cast<uint32_t>(r_px) && e.premul_bgra == premul_key) {
                bmp = e.bitmap;
                break;
            }
        }
    }

    if (!bmp) {
        const int dim = r_px * 2;
        std::vector<uint32_t> pixels(static_cast<size_t>(dim) * static_cast<size_t>(dim), 0u);
        const float rf = static_cast<float>(r_px);
        const float r2 = rf * rf;
        for (int py = 0; py < dim; ++py) {
            for (int px = 0; px < dim; ++px) {
                int hits = 0;
                for (int sy = 0; sy < 4; ++sy) {
                    const float dy =
                        (static_cast<float>(py) + (static_cast<float>(sy) + 0.5f) * 0.25f) - rf;
                    for (int sx = 0; sx < 4; ++sx) {
                        const float dx =
                            (static_cast<float>(px) + (static_cast<float>(sx) + 0.5f) * 0.25f) - rf;
                        if (dx * dx + dy * dy <= r2) {
                            ++hits;
                        }
                    }
                }
                if (hits > 0) {
                    const float cov = static_cast<float>(hits) * (1.0f / 16.0f);
                    const float a = std::clamp(ca * cov, 0.0f, 1.0f);
                    const uint32_t pab = static_cast<uint32_t>(std::lround(a * 255.0f));
                    const uint32_t prb = static_cast<uint32_t>(std::lround(cr * a * 255.0f));
                    const uint32_t pgb = static_cast<uint32_t>(std::lround(cg * a * 255.0f));
                    const uint32_t pbb = static_cast<uint32_t>(std::lround(cb * a * 255.0f));
                    pixels[static_cast<size_t>(py) * static_cast<size_t>(dim) +
                           static_cast<size_t>(px)] =
                        (pab << 24) | (prb << 16) | (pgb << 8) | pbb;
                }
            }
        }

        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f);
        ComPtr<ID2D1Bitmap1> created;
        if (SUCCEEDED(dc->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(dim), static_cast<UINT32>(dim)),
                pixels.data(),
                static_cast<UINT32>(dim * 4),
                &props,
                &created)) &&
            created != nullptr) {
            std::unique_lock lock(cache_mutex_);
            for (const auto& e : corner_disk_cache_) {
                if (e.r_px == static_cast<uint32_t>(r_px) && e.premul_bgra == premul_key) {
                    bmp = e.bitmap;
                    break;
                }
            }
            if (!bmp) {
                if (corner_disk_cache_.size() >= kMaxCachedCornerDisks) {
                    corner_disk_cache_.erase(corner_disk_cache_.begin());
                }
                bmp = created;
                corner_disk_cache_.push_back(
                    CornerDiskCacheEntry{static_cast<uint32_t>(r_px), premul_key, std::move(created)});
            }
        }
    }

    if (!bmp) {
        if (auto* br = GetOrCreateSolidBrush(color)) {
            dc->FillRectangle(D2D1::RectF(x0, y0, x1, y1), br);
        }
        return;
    }

    const float r_dip = static_cast<float>(r_px) * inv_s;
    const float r_src = static_cast<float>(r_px);
    const float d_src = static_cast<float>(r_px * 2);

    const D2D1_RECT_F s_tl = D2D1::RectF(0.0f, 0.0f, r_src, r_src);
    const D2D1_RECT_F s_tr = D2D1::RectF(r_src, 0.0f, d_src, r_src);
    const D2D1_RECT_F s_bl = D2D1::RectF(0.0f, r_src, r_src, d_src);
    const D2D1_RECT_F s_br = D2D1::RectF(r_src, r_src, d_src, d_src);

    const D2D1_RECT_F d_tl = D2D1::RectF(x0, y0, x0 + r_dip, y0 + r_dip);
    const D2D1_RECT_F d_tr = D2D1::RectF(x1 - r_dip, y0, x1, y0 + r_dip);
    const D2D1_RECT_F d_bl = D2D1::RectF(x0, y1 - r_dip, x0 + r_dip, y1);
    const D2D1_RECT_F d_br = D2D1::RectF(x1 - r_dip, y1 - r_dip, x1, y1);

    dc->DrawBitmap(bmp.Get(), &d_tl, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_tl);
    dc->DrawBitmap(bmp.Get(), &d_tr, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_tr);
    dc->DrawBitmap(bmp.Get(), &d_bl, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_bl);
    dc->DrawBitmap(bmp.Get(), &d_br, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_br);

    if (px_w > r_px * 2 || px_h > r_px * 2) {
        if (auto* br = GetOrCreateSolidBrush(color)) {
            const auto prev_aa = dc->GetAntialiasMode();
            dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            if (px_w > r_px * 2) {
                dc->FillRectangle(D2D1::RectF(x0 + r_dip, y0, x1 - r_dip, y0 + r_dip), br);
                dc->FillRectangle(D2D1::RectF(x0 + r_dip, y1 - r_dip, x1 - r_dip, y1), br);
            }
            if (px_h > r_px * 2) {
                dc->FillRectangle(D2D1::RectF(x0, y0 + r_dip, x1, y1 - r_dip), br);
            }
            dc->SetAntialiasMode(prev_aa);
        }
    }
}

size_t BrushAndFontCache::GetCachedTextLayoutCount() const noexcept {
    std::shared_lock lock(cache_mutex_);
    return text_layout_cache_.size();
}

void BrushAndFontCache::DrawWindowsStartLogo(
    ID2D1RenderTarget* render_target,
    const RectF& bounds_dip,
    ID2D1Brush* brush,
    float logo_size_dip) const noexcept {
    if (render_target == nullptr || brush == nullptr || bounds_dip.IsEmpty()) {
        return;
    }

    const float total_size = std::clamp(logo_size_dip, 6.0f, 96.0f);
    const float gap = (std::max)(1.5f, total_size * 0.10f);
    const float pane = (std::max)(2.0f, (total_size - gap) * 0.5f);
    const float radius = std::clamp(total_size * 0.085f, 0.9f, 2.5f);

    const PointF center = bounds_dip.Center();
    const float x0 = center.x - total_size * 0.5f;
    const float y0 = center.y - total_size * 0.5f;
    const float x1 = x0 + pane + gap;
    const float y1 = y0 + pane + gap;

    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x0, y0, x0 + pane, y0 + pane), radius, radius),
        brush);
    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x1, y0, x1 + pane, y0 + pane), radius, radius),
        brush);
    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x0, y1, x0 + pane, y1 + pane), radius, radius),
        brush);
    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x1, y1, x1 + pane, y1 + pane), radius, radius),
        brush);
}

void BrushAndFontCache::DrawWindowsStartLogoShaded(
    ID2D1RenderTarget* render_target,
    const RectF& bounds_dip,
    float logo_size_dip,
    bool brighten_active) {
    if (render_target == nullptr || bounds_dip.IsEmpty()) {
        return;
    }

    bool is_dark_mode = true;
    {
        std::shared_lock lock(cache_mutex_);
        is_dark_mode = active_theme_.is_dark_mode;
    }

    // Use luminance-calibrated AccentTextFill (matching File Explorer navigation tree icons)
    // so the 4-pane Start logo stays crisp over translucent glass even on same-accent wallpapers.
    ColorRgba base_accent = GetBrushColor(ThemeBrushRole::AccentTextFill);
    if (base_accent.a <= 0.01f) {
        base_accent = GetBrushColor(ThemeBrushRole::Accent);
    }
    if (base_accent.a <= 0.01f) {
        base_accent = is_dark_mode
            ? ColorRgba::FromBytes(96, 205, 255, 255)
            : ColorRgba::FromBytes(0, 90, 158, 255);
    }
    if (brighten_active) {
        base_accent = is_dark_mode
            ? LightenColor(base_accent, 0.10f)
            : LiftColorPreservingHue(base_accent, 1.08f);
    }

    // Authentic Win11 4-quadrant tonal shading (brighter top-left -> deeper bottom-right),
    // staying inside the calibrated sweet spot in both modes without overshooting:
    // - Dark mode: AccentTextFill is already calibrated bright (L >= 0.52), so anchor TL at
    //   AccentTextFill and shade TR/BL/BR gently downward instead of double-lightening into glare.
    // - Light mode: AccentTextFill is already calibrated deep (L <= 0.11), so anchor BR at
    //   AccentTextFill and lift TL/TR/BL via HSV value scaling so solid panes stay vivid.
    const ColorRgba tl_col = is_dark_mode
        ? base_accent
        : LiftColorPreservingHue(base_accent, 1.24f);
    const ColorRgba tr_col = is_dark_mode
        ? DarkenColor(base_accent, 0.08f)
        : LiftColorPreservingHue(base_accent, 1.13f);
    const ColorRgba bl_col = is_dark_mode
        ? DarkenColor(base_accent, 0.12f)
        : LiftColorPreservingHue(base_accent, 1.08f);
    const ColorRgba br_col = is_dark_mode
        ? DarkenColor(base_accent, 0.20f)
        : base_accent;

    ID2D1SolidColorBrush* tl_br = GetOrCreateSolidBrush(tl_col);
    ID2D1SolidColorBrush* tr_br = GetOrCreateSolidBrush(tr_col);
    ID2D1SolidColorBrush* bl_br = GetOrCreateSolidBrush(bl_col);
    ID2D1SolidColorBrush* br_br = GetOrCreateSolidBrush(br_col);
    if (!tl_br || !tr_br || !bl_br || !br_br) {
        ID2D1Brush* fallback_br = GetBrush(ThemeBrushRole::AccentTextFill);
        if (fallback_br == nullptr) {
            fallback_br = GetBrush(ThemeBrushRole::Accent);
        }
        DrawWindowsStartLogo(render_target, bounds_dip, fallback_br, logo_size_dip);
        return;
    }

    float dpi_x = 96.0f;
    float dpi_y = 96.0f;
    render_target->GetDpi(&dpi_x, &dpi_y);
    const float scale_x = (dpi_x > 1.0f) ? (dpi_x / 96.0f) : 1.0f;
    const float scale_y = (dpi_y > 1.0f) ? (dpi_y / 96.0f) : 1.0f;

    const float total_size = std::clamp(logo_size_dip, 6.0f, 96.0f);
    const float gap_dip_raw = (std::max)(1.5f, total_size * 0.10f);
    const float pane_dip_raw = (std::max)(2.0f, (total_size - gap_dip_raw) * 0.5f);

    const float gap_x = (std::max)(1.0f, std::round(gap_dip_raw * scale_x)) / scale_x;
    const float gap_y = (std::max)(1.0f, std::round(gap_dip_raw * scale_y)) / scale_y;
    const float pane_x = (std::max)(2.0f, std::round(pane_dip_raw * scale_x)) / scale_x;
    const float pane_y = (std::max)(2.0f, std::round(pane_dip_raw * scale_y)) / scale_y;
    const float snapped_w = pane_x * 2.0f + gap_x;
    const float snapped_h = pane_y * 2.0f + gap_y;
    const float radius = std::clamp(total_size * 0.085f, 0.9f, 2.5f);

    const PointF center = bounds_dip.Center();
    const float x0 = std::round((center.x - snapped_w * 0.5f) * scale_x) / scale_x;
    const float y0 = std::round((center.y - snapped_h * 0.5f) * scale_y) / scale_y;
    const float x1 = x0 + pane_x + gap_x;
    const float y1 = y0 + pane_y + gap_y;

    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x0, y0, x0 + pane_x, y0 + pane_y), radius, radius),
        tl_br);
    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x1, y0, x1 + pane_x, y0 + pane_y), radius, radius),
        tr_br);
    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x0, y1, x0 + pane_x, y1 + pane_y), radius, radius),
        bl_br);
    render_target->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(x1, y1, x1 + pane_x, y1 + pane_y), radius, radius),
        br_br);
}

void BrushAndFontCache::DrawWin11TaskViewIcon(
    ID2D1RenderTarget* render_target,
    const RectF& bounds_dip,
    float icon_size_dip,
    bool hovered_or_active) {
    if (render_target == nullptr || bounds_dip.IsEmpty()) {
        return;
    }

    bool is_dark_mode = true;
    {
        std::shared_lock lock(cache_mutex_);
        is_dark_mode = active_theme_.is_dark_mode;
    }

    float dpi_x = 96.0f;
    float dpi_y = 96.0f;
    render_target->GetDpi(&dpi_x, &dpi_y);
    const float scale_x = (dpi_x > 1.0f) ? (dpi_x / 96.0f) : 1.0f;
    const float scale_y = (dpi_y > 1.0f) ? (dpi_y / 96.0f) : 1.0f;
    auto snap_x = [scale_x](float v) noexcept { return std::round(v * scale_x) / scale_x; };
    auto snap_y = [scale_y](float v) noexcept { return std::round(v * scale_y) / scale_y; };

    const float box = std::clamp(icon_size_dip, 10.0f, 64.0f);
    const float card_w = (std::max)(6.0f, snap_x(box * 0.66f));
    const float card_h = (std::max)(5.0f, snap_y(box * 0.56f));
    const float offset_x = (std::max)(3.0f, snap_x(box * 0.28f));
    const float offset_y = (std::max)(3.0f, snap_y(box * 0.28f));
    const float total_w = card_w + offset_x;
    const float total_h = card_h + offset_y;
    const float radius = std::clamp(box * 0.135f, 1.5f, 4.0f);
    const float gap_x = (std::max)(1.0f, snap_x(std::clamp(box * 0.082f, 1.35f, 2.4f)));
    const float gap_y = (std::max)(1.0f, snap_y(std::clamp(box * 0.082f, 1.35f, 2.4f)));

    const PointF center = bounds_dip.Center();
    const float bx = snap_x(center.x - total_w * 0.5f);
    const float by = snap_y(center.y - total_h * 0.5f);
    const float fx = bx + offset_x;
    const float fy = by + offset_y;

    // Use luminance-calibrated AccentTextFill (mirroring DrawWindowsStartLogoShaded)
    // to pair deep and light accent tones cleanly in both dark and light modes.
    ColorRgba base_accent = GetBrushColor(ThemeBrushRole::AccentTextFill);
    if (base_accent.a <= 0.01f) {
        base_accent = GetBrushColor(ThemeBrushRole::Accent);
    }
    if (base_accent.a <= 0.01f) {
        base_accent = is_dark_mode
            ? ColorRgba::FromBytes(96, 205, 255, 255)
            : ColorRgba::FromBytes(0, 90, 158, 255);
    }
    if (hovered_or_active) {
        base_accent = is_dark_mode
            ? LightenColor(base_accent, 0.10f)
            : LiftColorPreservingHue(base_accent, 1.08f);
    }

    // Two-tone solid accent cards separated by a true transparent negative-space cutout
    // (same visual language as the 4-pane Start logo: real taskbar glass shines cleanly
    // through the gap, with zero opaque halo or clashing border).
    const ColorRgba front_fill = is_dark_mode
        ? base_accent.WithAlpha(1.0f)
        : LiftColorPreservingHue(base_accent, 1.14f).WithAlpha(1.0f);
    const ColorRgba back_fill = is_dark_mode
        ? DarkenColor(base_accent, 0.30f).WithAlpha(1.0f)
        : LightenColor(LiftColorPreservingHue(base_accent, 1.24f), 0.38f).WithAlpha(1.0f);

    ID2D1SolidColorBrush* back_fill_br = GetOrCreateSolidBrush(back_fill);
    ID2D1SolidColorBrush* front_fill_br = GetOrCreateSolidBrush(front_fill);

    const D2D1_ROUNDED_RECT back_rr = D2D1::RoundedRect(
        D2D1::RectF(bx, by, bx + card_w, by + card_h), radius, radius);
    const D2D1_ROUNDED_RECT front_rr = D2D1::RoundedRect(
        D2D1::RectF(fx, fy, fx + card_w, fy + card_h), radius, radius);
    const float cutout_r = radius + (std::max)(gap_x, gap_y) * 0.65f;
    const D2D1_ROUNDED_RECT cutout_rr = D2D1::RoundedRect(
        D2D1::RectF(fx - gap_x, fy - gap_y, fx + card_w + gap_x, fy + card_h + gap_y),
        cutout_r,
        cutout_r);

    if (back_fill_br) {
        bool drew_cutout = false;
        ComPtr<ID2D1Factory> factory;
        render_target->GetFactory(&factory);
        if (factory) {
            ComPtr<ID2D1RoundedRectangleGeometry> back_geom;
            ComPtr<ID2D1RoundedRectangleGeometry> cutout_geom;
            ComPtr<ID2D1PathGeometry> clipped_back;
            if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(back_rr, &back_geom)) &&
                SUCCEEDED(factory->CreateRoundedRectangleGeometry(cutout_rr, &cutout_geom)) &&
                SUCCEEDED(factory->CreatePathGeometry(&clipped_back)) &&
                back_geom && cutout_geom && clipped_back) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(clipped_back->Open(&sink)) && sink) {
                    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
                    const HRESULT hr = back_geom->CombineWithGeometry(
                        cutout_geom.Get(),
                        D2D1_COMBINE_MODE_EXCLUDE,
                        nullptr,
                        sink.Get());
                    (void)sink->Close();
                    if (SUCCEEDED(hr)) {
                        render_target->FillGeometry(clipped_back.Get(), back_fill_br);
                        drew_cutout = true;
                    }
                }
            }
        }
        if (!drew_cutout) {
            render_target->FillRoundedRectangle(back_rr, back_fill_br);
        }
    }
    if (front_fill_br) {
        render_target->FillRoundedRectangle(front_rr, front_fill_br);
    }
}

void BrushAndFontCache::DrawLauncherSearchLogo(
    ID2D1RenderTarget* render_target,
    const RectF& bounds_dip,
    float logo_size_dip) {
    if (render_target == nullptr || bounds_dip.IsEmpty()) {
        return;
    }

    ColorRgba base_accent = GetBrushColor(ThemeBrushRole::Accent);
    if (base_accent.a <= 0.01f) {
        base_accent = ColorRgba::FromBytes(0, 120, 212, 255);
    }
    const uint32_t accent_key = PackColorKey(base_accent);

    ComPtr<ID2D1StrokeStyle> round_stroke;
    ComPtr<ID2D1LinearGradientBrush> grad_brush;
    {
        std::shared_lock lock(cache_mutex_);
        round_stroke = round_cap_stroke_style_;
        if (launcher_search_gradient_brush_ && launcher_search_gradient_accent_key_ == accent_key) {
            grad_brush = launcher_search_gradient_brush_;
        }
    }

    if (render_engine_ != nullptr) {
        ID2D1Factory1* factory = render_engine_->GetD2DFactory();
        if (factory != nullptr && !round_stroke) {
            ComPtr<ID2D1StrokeStyle> built_stroke;
            const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_LINE_JOIN_ROUND);
            (void)factory->CreateStrokeStyle(props, nullptr, 0, &built_stroke);
            if (built_stroke) {
                std::unique_lock lock(cache_mutex_);
                if (!round_cap_stroke_style_) {
                    round_cap_stroke_style_ = std::move(built_stroke);
                }
                round_stroke = round_cap_stroke_style_;
            }
        }

        if (!grad_brush) {
            ComPtr<ID2D1LinearGradientBrush> built_grad;
            {
                auto device_lock = render_engine_->AcquireDeviceLock();
                ID2D1DeviceContext* shared_ctx = device_lock.GetSharedD2DContext();
                if (shared_ctx != nullptr) {
                    // Match Win11 Start logo tonal range: crisp bright top-left -> rich bottom-right accent.
                    const D2D1_GRADIENT_STOP stops[3] = {
                        {0.00f, ToD2DColor(LightenColor(base_accent, 0.34f))},
                        {0.55f, ToD2DColor(LightenColor(base_accent, 0.12f))},
                        {1.00f, ToD2DColor(DarkenColor(base_accent, 0.06f))},
                    };
                    ComPtr<ID2D1GradientStopCollection> stop_col;
                    if (SUCCEEDED(shared_ctx->CreateGradientStopCollection(
                            stops,
                            3,
                            D2D1_GAMMA_2_2,
                            D2D1_EXTEND_MODE_CLAMP,
                            &stop_col)) &&
                        stop_col) {
                        const D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES grad_props =
                            D2D1::LinearGradientBrushProperties(
                                D2D1::Point2F(0.0f, 0.0f),
                                D2D1::Point2F(1.0f, 1.0f));
                        (void)shared_ctx->CreateLinearGradientBrush(
                            grad_props,
                            stop_col.Get(),
                            &built_grad);
                    }
                }
            }

            if (built_grad) {
                std::unique_lock lock(cache_mutex_);
                launcher_search_gradient_brush_ = built_grad;
                launcher_search_gradient_accent_key_ = accent_key;
                grad_brush = std::move(built_grad);
            }
        }
    }

    const float total_size = std::clamp(logo_size_dip, 10.0f, 256.0f);
    const PointF center = bounds_dip.Center();
    const float x0 = center.x - total_size * 0.5f;
    const float y0 = center.y - total_size * 0.5f;

    const float cx = x0 + total_size * 0.43f;
    const float cy = y0 + total_size * 0.43f;
    const float r_outer = total_size * 0.355f;
    const float ring_w = (std::max)(1.5f, total_size * 0.105f);
    const float r_mid = r_outer - ring_w * 0.5f;

    constexpr float kInvSqrt2 = 0.70710678f;
    const float hx0 = cx + r_mid * kInvSqrt2;
    const float hy0 = cy + r_mid * kInvSqrt2;
    const float hx1 = x0 + total_size * 0.865f;
    const float hy1 = y0 + total_size * 0.865f;
    const float handle_w = (std::max)(1.8f, total_size * 0.118f);

    ID2D1Brush* frame_brush = nullptr;
    if (grad_brush) {
        grad_brush->SetStartPoint(D2D1::Point2F(x0 + total_size * 0.08f, y0 + total_size * 0.08f));
        grad_brush->SetEndPoint(D2D1::Point2F(x0 + total_size * 0.90f, y0 + total_size * 0.90f));
        frame_brush = grad_brush.Get();
    } else {
        frame_brush = GetBrush(ThemeBrushRole::Accent);
    }
    if (frame_brush == nullptr) {
        return;
    }

    // 1. Clean rounded magnifying glass handle
    render_target->DrawLine(
        D2D1::Point2F(hx0, hy0),
        D2D1::Point2F(hx1, hy1),
        frame_brush,
        handle_w,
        round_stroke.Get());

    // 2. Crisp open Fluent accent ring (lets the real Mica/Acrylic surface shine cleanly through)
    render_target->DrawEllipse(
        D2D1::Ellipse(D2D1::Point2F(cx, cy), r_mid, r_mid),
        frame_brush,
        ring_w);
}

void BrushAndFontCache::DrawModernBatteryIcon(
    ID2D1RenderTarget* render_target,
    const RectF& bounds_dip,
    const os::BatteryStatusSnapshot& bat,
    uint32_t dpi,
    float opacity,
    float target_width_dip) {
    if (render_target == nullptr || bounds_dip.IsEmpty() || opacity <= 0.005f) {
        return;
    }

    const float clamped_alpha = std::clamp(opacity, 0.0f, 1.0f);
    const float px_per_dip = (dpi > 0u) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
    const float inv_px = 1.0f / px_per_dip;
    const float scale = std::clamp(target_width_dip / 18.75f, 0.70f, 2.0f);

    // Minimalist pixel-snapped capsule (~16.5 x 8.8 DIP body + 1.0 gap + 1.25 x 3.6 terminal = 18.75 x 8.8 DIP)
    const float stroke_px = (std::max)(1.0f, std::round(1.0f * scale * px_per_dip));
    const float stroke_dip = stroke_px * inv_px;
    const float half_stroke_dip = stroke_dip * 0.5f;

    const float body_w_px = (std::max)(11.0f, std::round(16.5f * scale * px_per_dip));
    const float body_h_px = (std::max)(7.0f, std::round(8.8f * scale * px_per_dip));

    const float cap_gap_px = (std::max)(1.0f, std::round(1.0f * scale * px_per_dip));
    const float cap_w_px = (std::max)(1.0f, std::round(1.25f * scale * px_per_dip));
    float cap_h_px = (std::max)(3.0f, std::round(3.6f * scale * px_per_dip));
    if ((static_cast<int32_t>(cap_h_px) & 1) != (static_cast<int32_t>(body_h_px) & 1)) {
        cap_h_px += 1.0f;
    }

    const float total_w_px = body_w_px + cap_gap_px + cap_w_px;
    const PointF center = bounds_dip.Center();
    const float left_px = std::round(center.x * px_per_dip - total_w_px * 0.5f);
    const float top_px = std::round(center.y * px_per_dip - body_h_px * 0.5f);

    const float body_left = left_px * inv_px;
    const float body_top = top_px * inv_px;
    const float body_right = (left_px + body_w_px) * inv_px;
    const float body_bottom = (top_px + body_h_px) * inv_px;
    const float body_radius = 2.4f * scale;
    const float inner_radius = (std::max)(0.8f, body_radius - stroke_dip);

    bool is_dark_mode = true;
    {
        std::shared_lock lock(cache_mutex_);
        is_dark_mode = active_theme_.is_dark_mode;
    }

    const ColorRgba primary_col = GetBrushColor(ThemeBrushRole::TextPrimary);
    const ThemeBrushRole state_role = ResolveBatteryBrushRole(bat);
    const ColorRgba fill_base_col = GetBrushColor(state_role);

    const bool urgent_empty =
        (bat.visual_state == os::BatteryVisualState::DischargingCritical && bat.percent <= 5u);
    ColorRgba border_col = urgent_empty ? fill_base_col : primary_col;
    border_col.a *= 0.92f * clamped_alpha;

    ColorRgba track_col = primary_col;
    track_col.a *= (is_dark_mode ? 0.10f : 0.08f) * clamped_alpha;

    ColorRgba cap_col = primary_col;
    cap_col.a *= 0.82f * clamped_alpha;

    const bool show_ac_bolt =
        bat.ac_online || bat.is_charging ||
        bat.visual_state == os::BatteryVisualState::Charging ||
        bat.visual_state == os::BatteryVisualState::PluggedInNotCharging ||
        bat.visual_state == os::BatteryVisualState::PluggedInFull;

    ID2D1Factory3* factory = (render_engine_ != nullptr) ? render_engine_->GetD2DFactory() : nullptr;
    ID2D1PathGeometry* bolt_geom = nullptr;
    ID2D1PathGeometry* cutout_geom = nullptr;

    if (show_ac_bolt && factory != nullptr) {
        {
            std::shared_lock lock(cache_mutex_);
            bolt_geom = battery_bolt_geometry_.Get();
            cutout_geom = battery_bolt_cutout_geometry_.Get();
        }

        if (bolt_geom == nullptr || cutout_geom == nullptr) {
            ComPtr<ID2D1PathGeometry> raw_bolt;
            if (SUCCEEDED(factory->CreatePathGeometry(&raw_bolt)) && raw_bolt) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(raw_bolt->Open(&sink)) && sink) {
                    // Sleek minimalist two-blade lightning bolt centered at (0, 0)
                    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
                    sink->BeginFigure(D2D1::Point2F(0.52f, -3.15f), D2D1_FIGURE_BEGIN_FILLED);
                    const D2D1_POINT_2F pts[5] = {
                        D2D1::Point2F(0.14f, -0.16f),
                        D2D1::Point2F(1.50f, -0.16f),
                        D2D1::Point2F(-0.52f, 3.15f),
                        D2D1::Point2F(-0.14f, 0.16f),
                        D2D1::Point2F(-1.50f, 0.16f),
                    };
                    sink->AddLines(pts, 5);
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    (void)sink->Close();
                }
            }

            ComPtr<ID2D1StrokeStyle> round_stroke;
            const D2D1_STROKE_STYLE_PROPERTIES stroke_props = D2D1::StrokeStyleProperties(
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_CAP_STYLE_ROUND,
                D2D1_LINE_JOIN_ROUND,
                2.0f);
            (void)factory->CreateStrokeStyle(stroke_props, nullptr, 0, &round_stroke);

            auto build_widened_union = [&](float width) -> ComPtr<ID2D1PathGeometry> {
                if (!raw_bolt || !round_stroke) {
                    return nullptr;
                }
                ComPtr<ID2D1PathGeometry> widened;
                if (FAILED(factory->CreatePathGeometry(&widened)) || !widened) {
                    return nullptr;
                }
                ComPtr<ID2D1GeometrySink> wsink;
                if (FAILED(widened->Open(&wsink)) || !wsink) {
                    return nullptr;
                }
                wsink->SetFillMode(D2D1_FILL_MODE_WINDING);
                const HRESULT whr = raw_bolt->Widen(width, round_stroke.Get(), nullptr, wsink.Get());
                (void)wsink->Close();
                if (FAILED(whr)) {
                    return nullptr;
                }

                ComPtr<ID2D1PathGeometry> combined;
                if (FAILED(factory->CreatePathGeometry(&combined)) || !combined) {
                    return nullptr;
                }
                ComPtr<ID2D1GeometrySink> csink;
                if (FAILED(combined->Open(&csink)) || !csink) {
                    return nullptr;
                }
                csink->SetFillMode(D2D1_FILL_MODE_WINDING);
                const HRESULT chr = raw_bolt->CombineWithGeometry(
                    widened.Get(),
                    D2D1_COMBINE_MODE_UNION,
                    nullptr,
                    csink.Get());
                (void)csink->Close();
                return SUCCEEDED(chr) ? combined : nullptr;
            };

            ComPtr<ID2D1PathGeometry> built_bolt = build_widened_union(0.24f);
            ComPtr<ID2D1PathGeometry> built_cutout = build_widened_union(2.30f);

            std::unique_lock lock(cache_mutex_);
            if (!battery_bolt_geometry_ && built_bolt) {
                battery_bolt_geometry_ = std::move(built_bolt);
            }
            if (!battery_bolt_cutout_geometry_ && built_cutout) {
                battery_bolt_cutout_geometry_ = std::move(built_cutout);
            }
            bolt_geom = battery_bolt_geometry_.Get();
            cutout_geom = battery_bolt_cutout_geometry_.Get();
        }
    }

    const bool has_top_left_bolt = (show_ac_bolt && factory != nullptr && bolt_geom != nullptr && cutout_geom != nullptr);
    const D2D1_MATRIX_3X2_F bolt_to_dip =
        D2D1::Matrix3x2F::Scale(scale, scale) *
        D2D1::Matrix3x2F::Translation(body_left + 1.45f * scale, body_top + 1.15f * scale);

    auto fill_rrect_with_cutout = [&](const D2D1_ROUNDED_RECT& rr, ID2D1Brush* br) {
        if (br == nullptr) {
            return;
        }
        if (!has_top_left_bolt) {
            render_target->FillRoundedRectangle(rr, br);
            return;
        }
        ComPtr<ID2D1RoundedRectangleGeometry> rr_geom;
        if (FAILED(factory->CreateRoundedRectangleGeometry(rr, &rr_geom)) || !rr_geom) {
            render_target->FillRoundedRectangle(rr, br);
            return;
        }
        ComPtr<ID2D1PathGeometry> clipped;
        if (FAILED(factory->CreatePathGeometry(&clipped)) || !clipped) {
            render_target->FillRoundedRectangle(rr, br);
            return;
        }
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(clipped->Open(&sink)) || !sink) {
            render_target->FillRoundedRectangle(rr, br);
            return;
        }
        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        const HRESULT hr = rr_geom->CombineWithGeometry(
            cutout_geom,
            D2D1_COMBINE_MODE_EXCLUDE,
            &bolt_to_dip,
            sink.Get());
        (void)sink->Close();
        if (SUCCEEDED(hr)) {
            render_target->FillGeometry(clipped.Get(), br);
        } else {
            render_target->FillRoundedRectangle(rr, br);
        }
    };

    const D2D1_ROUNDED_RECT outer_body_rr = D2D1::RoundedRect(
        D2D1::RectF(body_left, body_top, body_right, body_bottom),
        body_radius,
        body_radius);
    const D2D1_ROUNDED_RECT inner_body_rr = D2D1::RoundedRect(
        D2D1::RectF(
            body_left + stroke_dip,
            body_top + stroke_dip,
            body_right - stroke_dip,
            body_bottom - stroke_dip),
        inner_radius,
        inner_radius);

    // 1. Subtle translucent capsule track + crisp pixel-snapped rounded border (with top-left bolt cutout when plugged in)
    fill_rrect_with_cutout(inner_body_rr, GetOrCreateSolidBrush(track_col));

    if (ID2D1SolidColorBrush* border_br = GetOrCreateSolidBrush(border_col)) {
        if (!has_top_left_bolt) {
            render_target->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(
                        body_left + half_stroke_dip,
                        body_top + half_stroke_dip,
                        body_right - half_stroke_dip,
                        body_bottom - half_stroke_dip),
                    (std::max)(0.8f, body_radius - half_stroke_dip),
                    (std::max)(0.8f, body_radius - half_stroke_dip)),
                border_br,
                stroke_dip);
        } else {
            ComPtr<ID2D1RoundedRectangleGeometry> outer_geom;
            ComPtr<ID2D1RoundedRectangleGeometry> inner_geom;
            ComPtr<ID2D1PathGeometry> ring_geom;
            if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(outer_body_rr, &outer_geom)) &&
                SUCCEEDED(factory->CreateRoundedRectangleGeometry(inner_body_rr, &inner_geom)) &&
                SUCCEEDED(factory->CreatePathGeometry(&ring_geom)) &&
                outer_geom && inner_geom && ring_geom) {
                ComPtr<ID2D1GeometrySink> rsink;
                if (SUCCEEDED(ring_geom->Open(&rsink)) && rsink) {
                    rsink->SetFillMode(D2D1_FILL_MODE_WINDING);
                    const HRESULT rhr = outer_geom->CombineWithGeometry(
                        inner_geom.Get(),
                        D2D1_COMBINE_MODE_EXCLUDE,
                        nullptr,
                        rsink.Get());
                    (void)rsink->Close();
                    if (SUCCEEDED(rhr)) {
                        ComPtr<ID2D1PathGeometry> clipped_ring;
                        if (SUCCEEDED(factory->CreatePathGeometry(&clipped_ring)) && clipped_ring) {
                            ComPtr<ID2D1GeometrySink> csink;
                            if (SUCCEEDED(clipped_ring->Open(&csink)) && csink) {
                                csink->SetFillMode(D2D1_FILL_MODE_WINDING);
                                const HRESULT chr = ring_geom->CombineWithGeometry(
                                    cutout_geom,
                                    D2D1_COMBINE_MODE_EXCLUDE,
                                    &bolt_to_dip,
                                    csink.Get());
                                (void)csink->Close();
                                if (SUCCEEDED(chr)) {
                                    render_target->FillGeometry(clipped_ring.Get(), border_br);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // 2. Detached rounded positive terminal cap on the right
    if (ID2D1SolidColorBrush* cap_br = GetOrCreateSolidBrush(cap_col)) {
        const float cap_left = (left_px + body_w_px + cap_gap_px) * inv_px;
        const float cap_right = (left_px + total_w_px) * inv_px;
        const float cap_top_px = top_px + (body_h_px - cap_h_px) * 0.5f;
        const float cap_top = cap_top_px * inv_px;
        const float cap_bottom = (cap_top_px + cap_h_px) * inv_px;
        const float cap_r = (cap_right - cap_left) * 0.5f;
        render_target->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(cap_left, cap_top, cap_right, cap_bottom),
                cap_r,
                cap_r),
            cap_br);
    }

    // 3. Continuous proportional inner fill bar (pixel-snapped inset, clipped cleanly around top-left bolt)
    const uint32_t pct = (std::min<uint32_t>)(100u, bat.percent);
    if (pct > 0u) {
        const float pad_px = stroke_px + (std::max)(1.0f, std::round(0.95f * scale * px_per_dip));
        const float fill_left = (left_px + pad_px) * inv_px;
        const float fill_top = (top_px + pad_px) * inv_px;
        const float fill_bottom = (top_px + body_h_px - pad_px) * inv_px;
        const float max_fill_w = (std::max)(0.0f, (body_w_px - pad_px * 2.0f) * inv_px);
        if (max_fill_w > 0.5f && fill_bottom > fill_top) {
            const float raw_fill_w = max_fill_w * (static_cast<float>(pct) / 100.0f);
            const float min_sliver = (std::min)(max_fill_w, 1.8f * scale);
            const float fill_w = std::clamp(raw_fill_w, min_sliver, max_fill_w);
            const float fill_r = (std::min)(1.2f * scale, fill_w * 0.5f);

            ColorRgba fill_col = fill_base_col;
            fill_col.a *= 0.96f * clamped_alpha;
            fill_rrect_with_cutout(
                D2D1::RoundedRect(
                    D2D1::RectF(fill_left, fill_top, fill_left + fill_w, fill_bottom),
                    fill_r,
                    fill_r),
                GetOrCreateSolidBrush(fill_col));
        }
    }

    // 4. Minimalist top-left AC lightning bolt badge
    if (!has_top_left_bolt) {
        return;
    }

    ColorRgba bolt_col = primary_col;
    bolt_col.a *= clamped_alpha;
    if (ID2D1SolidColorBrush* bolt_br = GetOrCreateSolidBrush(bolt_col)) {
        D2D1_MATRIX_3X2_F prev_transform{};
        render_target->GetTransform(&prev_transform);
        render_target->SetTransform(bolt_to_dip * prev_transform);
        render_target->FillGeometry(bolt_geom, bolt_br);
        render_target->SetTransform(prev_transform);
    }
}

Microsoft::WRL::ComPtr<ID2D1StrokeStyle> BrushAndFontCache::GetOrCreateRoundStrokeStyle() {
    {
        std::shared_lock lock(cache_mutex_);
        if (round_cap_stroke_style_) {
            return round_cap_stroke_style_;
        }
    }
    if (render_engine_ == nullptr) {
        return nullptr;
    }
    ID2D1Factory1* factory = render_engine_->GetD2DFactory();
    if (factory == nullptr) {
        return nullptr;
    }
    ComPtr<ID2D1StrokeStyle> built;
    const D2D1_STROKE_STYLE_PROPERTIES props = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND);
    if (FAILED(factory->CreateStrokeStyle(props, nullptr, 0, &built)) || !built) {
        return nullptr;
    }
    std::unique_lock lock(cache_mutex_);
    if (!round_cap_stroke_style_) {
        round_cap_stroke_style_ = std::move(built);
    }
    return round_cap_stroke_style_;
}

bool BrushAndFontCache::TryDrawCustomVectorGlyph(
    ID2D1RenderTarget* render_target,
    wchar_t glyph_code,
    const RectF& bounds_dip,
    ID2D1Brush* brush,
    float icon_size_dip) {
    if (glyph_code < kCustomVectorGlyphFirst || glyph_code > kCustomVectorGlyphLast) {
        return false;
    }

    const size_t slot = static_cast<size_t>(glyph_code - kCustomVectorGlyphFirst);
    ComPtr<ID2D1PathGeometry> geom;
    {
        std::shared_lock lock(cache_mutex_);
        geom = custom_vector_geometries_[slot];
    }

    if (!geom && render_engine_ != nullptr) {
        if (ID2D1Factory1* factory = render_engine_->GetD2DFactory()) {
            ComPtr<ID2D1PathGeometry> built;
            if (SUCCEEDED(factory->CreatePathGeometry(&built)) && built) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(built->Open(&sink)) && sink) {
                    const auto add_rounded_rect = [&](float x, float y, float w, float h, float r) {
                        const D2D1_SIZE_F arc_r = D2D1::SizeF(r, r);
                        sink->BeginFigure(D2D1::Point2F(x + r, y), D2D1_FIGURE_BEGIN_HOLLOW);
                        sink->AddLine(D2D1::Point2F(x + w - r, y));
                        sink->AddArc(D2D1::ArcSegment(
                            D2D1::Point2F(x + w, y + r), arc_r, 0.0f,
                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sink->AddLine(D2D1::Point2F(x + w, y + h - r));
                        sink->AddArc(D2D1::ArcSegment(
                            D2D1::Point2F(x + w - r, y + h), arc_r, 0.0f,
                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sink->AddLine(D2D1::Point2F(x + r, y + h));
                        sink->AddArc(D2D1::ArcSegment(
                            D2D1::Point2F(x, y + h - r), arc_r, 0.0f,
                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sink->AddLine(D2D1::Point2F(x, y + r));
                        sink->AddArc(D2D1::ArcSegment(
                            D2D1::Point2F(x + r, y), arc_r, 0.0f,
                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    };

                    switch (static_cast<FluentIconGlyph>(glyph_code)) {
                        case FluentIconGlyph::Terminal: {
                            // Tight-corner (r=1.1) architectural modern Terminal window + crisp >_
                            add_rounded_rect(1.5f, 2.5f, 13.0f, 11.0f, 1.1f);
                            sink->BeginFigure(D2D1::Point2F(4.4f, 5.8f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(6.9f, 8.0f));
                            sink->AddLine(D2D1::Point2F(4.4f, 10.2f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            sink->BeginFigure(D2D1::Point2F(8.2f, 10.2f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(11.6f, 10.2f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            break;
                        }
                        case FluentIconGlyph::RecycleBinFull: {
                            // Exact SegoeIcons.ttf 0xE74D Contour-2 inner bin body for translucent accent fill
                            sink->SetFillMode(D2D1_FILL_MODE_WINDING);
                            sink->BeginFigure(D2D1::Point2F(2.56f, 3.0f), D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(D2D1::Point2F(13.44f, 3.0f));
                            sink->AddLine(D2D1::Point2F(12.16f, 14.12f));
                            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                                D2D1::Point2F(12.02f, 15.0f), D2D1::Point2F(11.16f, 15.0f)));
                            sink->AddLine(D2D1::Point2F(4.84f, 15.0f));
                            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                                D2D1::Point2F(3.98f, 15.0f), D2D1::Point2F(3.84f, 14.12f)));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            break;
                        }
                        case FluentIconGlyph::ShortcutArrow: {
                            // Fluent curved up-right shortcut arrow
                            sink->BeginFigure(D2D1::Point2F(2.8f, 12.8f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddBezier(D2D1::BezierSegment(
                                D2D1::Point2F(3.0f, 7.2f),
                                D2D1::Point2F(6.2f, 5.4f),
                                D2D1::Point2F(12.6f, 5.4f)));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            sink->BeginFigure(D2D1::Point2F(9.2f, 2.6f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(12.8f, 5.4f));
                            sink->AddLine(D2D1::Point2F(9.2f, 8.2f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            break;
                        }
                        case FluentIconGlyph::Hibernate: {
                            // Minimalist thin crescent moon + horizontal disk-sleep base bar
                            sink->BeginFigure(D2D1::Point2F(7.80f, 1.95f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddArc(D2D1::ArcSegment(
                                D2D1::Point2F(11.16f, 8.26f),
                                D2D1::SizeF(4.05f, 4.05f),
                                0.0f,
                                D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                D2D1_ARC_SIZE_LARGE));
                            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                                D2D1::Point2F(6.50f, 7.05f),
                                D2D1::Point2F(7.80f, 1.95f)));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->BeginFigure(D2D1::Point2F(3.2f, 13.4f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(12.8f, 13.4f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            break;
                        }
                        case FluentIconGlyph::Location: {
                            // Win11 Settings / Fluent location arrow (steep top-left edge, near-vertical right edge)
                            sink->BeginFigure(D2D1::Point2F(14.4f, 1.2f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(11.7f, 14.8f));
                            sink->AddLine(D2D1::Point2F(8.8f, 9.1f));
                            sink->AddLine(D2D1::Point2F(1.3f, 8.2f));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            break;
                        }
                        case FluentIconGlyph::ThemeSun: {
                            // Full-bleed optically centered horizon sunrise (matches footer em-box & optical balance)
                            // Upper sun semicircle: center (8.0, 10.7), radius 4.7
                            sink->BeginFigure(D2D1::Point2F(3.3f, 10.7f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddArc(D2D1::ArcSegment(
                                D2D1::Point2F(12.7f, 10.7f),
                                D2D1::SizeF(4.7f, 4.7f),
                                0.0f,
                                D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                D2D1_ARC_SIZE_SMALL));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            // Main horizon line
                            sink->BeginFigure(D2D1::Point2F(0.8f, 10.7f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(15.2f, 10.7f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            // Subtle reflection line below horizon
                            sink->BeginFigure(D2D1::Point2F(4.4f, 13.9f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(11.6f, 13.9f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            // Three crisp upward sun rays (top, top-left, top-right)
                            sink->BeginFigure(D2D1::Point2F(8.0f, 1.2f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(8.0f, 3.7f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            sink->BeginFigure(D2D1::Point2F(1.2f, 4.2f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(3.1f, 6.1f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            sink->BeginFigure(D2D1::Point2F(14.8f, 4.2f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(12.9f, 6.1f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            break;
                        }
                        case FluentIconGlyph::ThemeMoon: {
                            // Full-bleed optically centered starry crescent moon (optical centroid Y ~ 8.05)
                            // Exact intersection of outer circle C1(7.60, 8.15, r=6.25) and inner circle C2(11.30, 4.45, r=5.25)
                            sink->BeginFigure(D2D1::Point2F(6.673f, 1.969f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddArc(D2D1::ArcSegment(
                                D2D1::Point2F(13.781f, 9.077f),
                                D2D1::SizeF(6.25f, 6.25f),
                                0.0f,
                                D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                D2D1_ARC_SIZE_LARGE));
                            sink->AddArc(D2D1::ArcSegment(
                                D2D1::Point2F(6.673f, 1.969f),
                                D2D1::SizeF(5.25f, 5.25f),
                                0.0f,
                                D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                D2D1_ARC_SIZE_SMALL));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            // Primary 4-point sparkle star at (12.2, 2.8)
                            sink->BeginFigure(D2D1::Point2F(12.2f, 1.2f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(12.2f, 4.4f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            sink->BeginFigure(D2D1::Point2F(10.6f, 2.8f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(13.8f, 2.8f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            // Secondary subtle star dot at (14.7, 5.8) via round-cap micro-stroke
                            sink->BeginFigure(D2D1::Point2F(14.67f, 5.8f), D2D1_FIGURE_BEGIN_HOLLOW);
                            sink->AddLine(D2D1::Point2F(14.73f, 5.8f));
                            sink->EndFigure(D2D1_FIGURE_END_OPEN);
                            break;
                        }
                        default:
                            break;
                    }
                    if (SUCCEEDED(sink->Close())) {
                        std::unique_lock lock(cache_mutex_);
                        if (!custom_vector_geometries_[slot]) {
                            custom_vector_geometries_[slot] = std::move(built);
                        }
                        geom = custom_vector_geometries_[slot];
                    }
                }
            }
        }
    }

    const float clamped_size = std::clamp(icon_size_dip, 8.0f, 128.0f);
    const float scale = clamped_size / 16.0f;
    const PointF center = bounds_dip.Center();
    const float origin_x = center.x - clamped_size * 0.5f;
    const float origin_y = center.y - clamped_size * 0.5f;

    const D2D1_MATRIX_3X2_F icon_to_dip =
        D2D1::Matrix3x2F::Scale(scale, scale) *
        D2D1::Matrix3x2F::Translation(origin_x, origin_y);

    if (glyph_code == static_cast<wchar_t>(FluentIconGlyph::RecycleBinFull)) {
        // 1. Paint exact Contour-2 translucent Theme Accent fill inside the bin body
        if (geom) {
            float brush_alpha = brush->GetOpacity();
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> solid_brush;
            if (SUCCEEDED(brush->QueryInterface(IID_PPV_ARGS(&solid_brush))) && solid_brush) {
                brush_alpha *= solid_brush->GetColor().a;
            }
            ColorRgba accent = GetBrushColor(ThemeBrushRole::AccentTextFill);
            if (accent.a <= 0.01f) {
                accent = ColorRgba::FromBytes(0, 120, 212, 255);
            }
            accent.a = std::clamp(brush_alpha * 0.34f, 0.0f, 1.0f);
            if (ID2D1SolidColorBrush* fill_brush = GetOrCreateSolidBrush(accent)) {
                D2D1_MATRIX_3X2_F prev_transform{};
                render_target->GetTransform(&prev_transform);
                render_target->SetTransform(icon_to_dip * prev_transform);
                render_target->FillGeometry(geom.Get(), fill_brush);
                render_target->SetTransform(prev_transform);
            }
        }

        // 2. Paint crisp native Segoe Fluent Icons 0xE74D outline directly on top
        if (IDWriteTextFormat* icon_format = GetOrCreateIconFormat(clamped_size)) {
            const wchar_t bin_str[2] = {static_cast<wchar_t>(FluentIconGlyph::RecycleBinEmpty), L'\0'};
            if (auto layout = GetOrCreateTextLayout(
                    std::wstring_view(bin_str, 1), icon_format, bounds_dip.Width(), bounds_dip.Height(), false)) {
                render_target->DrawTextLayout(
                    D2D1::Point2F(bounds_dip.left, bounds_dip.top),
                    layout.Get(),
                    brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            } else {
                const D2D1_RECT_F layout_rect = D2D1::RectF(
                    bounds_dip.left, bounds_dip.top, bounds_dip.right, bounds_dip.bottom);
                render_target->DrawText(
                    bin_str, 1, icon_format, layout_rect, brush, D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }
        return true;
    }

    if (!geom) {
        return true;
    }

    ComPtr<ID2D1StrokeStyle> round_stroke = GetOrCreateRoundStrokeStyle();
    const float unit_stroke_w =
        (glyph_code == static_cast<wchar_t>(FluentIconGlyph::ShortcutArrow) ||
         glyph_code == static_cast<wchar_t>(FluentIconGlyph::ThemeSun) ||
         glyph_code == static_cast<wchar_t>(FluentIconGlyph::ThemeMoon))
            ? 1.02f
            : 0.98f;

    D2D1_MATRIX_3X2_F prev_transform{};
    render_target->GetTransform(&prev_transform);
    render_target->SetTransform(icon_to_dip * prev_transform);
    render_target->DrawGeometry(geom.Get(), brush, unit_stroke_w, round_stroke.Get());
    render_target->SetTransform(prev_transform);
    return true;
}

void BrushAndFontCache::DrawIconGlyph(
    ID2D1RenderTarget* render_target,
    wchar_t glyph_code,
    const RectF& bounds_dip,
    ID2D1Brush* brush,
    float icon_size_dip) {
    if (render_target == nullptr || brush == nullptr || glyph_code == 0 || bounds_dip.IsEmpty()) {
        return;
    }

    // 0xE782 is unassigned in Segoe Fluent Icons / Segoe MDL2 Assets; render crisp vector Win11 Start logo.
    if (glyph_code == static_cast<wchar_t>(FluentIconGlyph::WindowsLogo)) {
        DrawWindowsStartLogo(render_target, bounds_dip, brush, icon_size_dip);
        return;
    }

    // Custom lightweight D2D vector icons (PUA 0xF8F0..0xF8F6, device-independent lazy path cache).
    if (TryDrawCustomVectorGlyph(render_target, glyph_code, bounds_dip, brush, icon_size_dip)) {
        return;
    }

    IDWriteTextFormat* icon_format = GetOrCreateIconFormat(icon_size_dip);
    if (icon_format == nullptr) {
        return;
    }

    const float layout_w = bounds_dip.Width();
    const float layout_h = bounds_dip.Height();
    const D2D1_POINT_2F origin = D2D1::Point2F(bounds_dip.left, bounds_dip.top);
    const D2D1_RECT_F layout_rect = D2D1::RectF(
        bounds_dip.left,
        bounds_dip.top,
        bounds_dip.right,
        bounds_dip.bottom);

    auto draw_cached_glyph = [&](wchar_t code, ID2D1Brush* target_brush) {
        const wchar_t str[2] = {code, L'\0'};
        if (auto layout = GetOrCreateTextLayout(
                std::wstring_view(str, 1), icon_format, layout_w, layout_h, false)) {
            render_target->DrawTextLayout(
                origin,
                layout.Get(),
                target_brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
            return;
        }
        render_target->DrawText(
            str,
            1,
            icon_format,
            layout_rect,
            target_brush,
            D2D1_DRAW_TEXT_OPTIONS_NONE);
    };

    // For partial Wi-Fi signal levels (1..3 bars), paint a subtle full-bar background track
    // underneath in the same em-box so weak signals remain unmistakably recognizable as Wi-Fi.
    if (glyph_code == static_cast<wchar_t>(FluentIconGlyph::Wifi1) ||
        glyph_code == static_cast<wchar_t>(FluentIconGlyph::Wifi2) ||
        glyph_code == static_cast<wchar_t>(FluentIconGlyph::Wifi3)) {
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> solid_brush;
        if (SUCCEEDED(brush->QueryInterface(IID_PPV_ARGS(&solid_brush))) && solid_brush) {
            const D2D1_COLOR_F raw_col = solid_brush->GetColor();
            const float brush_op = solid_brush->GetOpacity();
            const ColorRgba track_col{
                raw_col.r,
                raw_col.g,
                raw_col.b,
                std::clamp(raw_col.a * brush_op * 0.28f, 0.0f, 1.0f)};
            if (ID2D1SolidColorBrush* track_brush = GetOrCreateSolidBrush(track_col)) {
                draw_cached_glyph(static_cast<wchar_t>(FluentIconGlyph::Wifi), track_brush);
            }
        }
    }

    draw_cached_glyph(glyph_code, brush);
}

} // namespace liteshell::core
