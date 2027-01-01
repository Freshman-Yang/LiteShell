#pragma once

#include "common/I18n.h"
#include "core/config/ThemeManager.h"
#include "os/pch.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::plugins::clipboard {

// Cross-module popup messages, hotkeys, and timer IDs (1:1 LiteClip-main)
inline constexpr UINT WM_APP_EXTERNAL_CLICK      = WM_APP + 1;
inline constexpr UINT WM_APP_HIDE_WINDOW         = WM_APP_EXTERNAL_CLICK;
inline constexpr UINT WM_APP_MOUSE_WHEEL         = WM_APP + 2;
inline constexpr UINT WM_APP_WORK_COMPLETE       = WM_APP + 3;
inline constexpr UINT WM_APP_ITEMS_CHANGED       = WM_APP + 4;
inline constexpr UINT WM_APP_NAV_KEY             = WM_APP + 5;
inline constexpr UINT WM_APP_EXTERNAL_FALLBACK   = WM_APP + 6;

inline constexpr int HOTKEY_ID_ESC               = 0x5101;
inline constexpr int HOTKEY_ID_UP                = 0x5102;
inline constexpr int HOTKEY_ID_DOWN              = 0x5103;
inline constexpr int HOTKEY_ID_ENTER             = 0x5104;
inline constexpr int HOTKEY_ID_SHIFT_ENTER       = 0x5105;
inline constexpr int HOTKEY_ID_DELETE            = 0x5106;

inline constexpr UINT_PTR TIMER_ID_DRAG_SCROLL   = 1;
inline constexpr UINT_PTR TIMER_ID_CLIP_DEBOUNCE = 2;
inline constexpr UINT_PTR TIMER_ID_ENTRANCE_ANIM = 3;

enum class ClipItemType : uint8_t {
    PlainText = 0,
    RichText  = 1,
    Image     = 2,
    Files     = 3,
};

enum class Tab : uint8_t {
    History = 0,
    Pinned  = 1,
};

using ActiveTab = Tab;

// Lightweight in-memory metadata index (never holds raw bitmaps or full HTML/RTF blobs)
struct ClipItem {
    uint64_t id = 0;
    ClipItemType type = ClipItemType::PlainText;
    uint64_t contentHash = 0;
    int64_t timestamp = 0;
    DWORD clipboardSeqNum = 0;   // System clipboard sequence number for zero-write passthrough paste
    bool isPinned = false;
    bool imageFirst = false;     // True when first image precedes first visible text in mixed preview
    bool isTabularPreview = false; // True when previewText holds row-per-line tabular rows (rendered NO_WRAP)

    std::wstring previewText;    // Up to 200 chars for UI card preview (empty for pure Image items)
    std::wstring textFileName;   // UTF-16LE plain text file name (txt_<id>.bin)
    std::wstring htmlFileName;   // HTML Format file name (html_<id>.bin)
    std::wstring rtfFileName;    // Rich Text Format file name (rtf_<id>.bin)
    std::wstring imageFileName;  // Semantic PNG for Image, or thumb_<id>.png for mixed rich-text
    std::wstring thumbFileName;  // Compressed preview PNG (thumb_<id>.png) for pure Image items (in-memory only)
    std::wstring assetDirName;   // Isolated directory for persisted local HTML image assets (assets_<id>)
    std::vector<std::wstring> filePaths; // Copied file/folder paths for ClipItemType::Files

    uint32_t imageWidth = 0;
    uint32_t imageHeight = 0;
    uint32_t charCount = 0;
};

using ClipItems = std::deque<ClipItem>;

// ============================================================================
// UI Layout Metrics (DIP - Exact Original LiteClip-main 360x420 Specification)
// ============================================================================
namespace Layout {
    inline constexpr float WINDOW_WIDTH       = 360.0f;
    inline constexpr float TOP_BAR_HEIGHT     = 40.0f;
    inline constexpr float NAV_BAR_HEIGHT     = 36.0f;
    inline constexpr float LIST_PAD_TOP       = 8.0f;
    inline constexpr float LIST_PAD_BOTTOM    = 8.0f;
    inline constexpr float LIST_PAD_HORZ      = 12.0f;

    // 文本项 = 1 个标准单位高度 (76 DIP)，间距 = 8 DIP
    // 图片项/短图文混排项 = 2 个文本项高度总和（含间距）= 76 * 2 + 8 = 160 DIP
    // 可视区域固定完整展示 4 个标准文本项高度（4 * 76 + 3 * 8 + 上下内边距 16 = 344 DIP）
    inline constexpr float CARD_TEXT_HEIGHT   = 76.0f;
    inline constexpr float CARD_HEIGHT_TEXT   = CARD_TEXT_HEIGHT;
    inline constexpr float CARD_HEIGHT        = CARD_TEXT_HEIGHT;
    inline constexpr float CARD_GAP           = 8.0f;
    inline constexpr float CARD_IMAGE_HEIGHT  = CARD_TEXT_HEIGHT * 2.0f + CARD_GAP; // 160.0f
    inline constexpr float CARD_HEIGHT_IMAGE  = CARD_IMAGE_HEIGHT;
    inline constexpr float VIEWPORT_HEIGHT    = LIST_PAD_TOP + (CARD_TEXT_HEIGHT * 4.0f + CARD_GAP * 3.0f) + LIST_PAD_BOTTOM; // 344.0f
    inline constexpr float WINDOW_HEIGHT      = TOP_BAR_HEIGHT + NAV_BAR_HEIGHT + VIEWPORT_HEIGHT; // 420.0f

    inline constexpr float CARD_ACTION_WIDTH  = 32.0f;  // 卡片右侧操作区宽度

    inline constexpr float ENTRANCE_SLIDE_DIP   = 8.0f;
    inline constexpr float ENTRANCE_DURATION_MS = 140.0f;
} // namespace Layout

inline constexpr float kWinWidth          = Layout::WINDOW_WIDTH;
inline constexpr float kWinHeight         = Layout::WINDOW_HEIGHT;
inline constexpr float kTopBarHeight      = Layout::TOP_BAR_HEIGHT;
inline constexpr float kNavBarHeight      = Layout::NAV_BAR_HEIGHT;
inline constexpr float kCardHeight        = Layout::CARD_TEXT_HEIGHT;
inline constexpr float kCardImageHeight   = Layout::CARD_IMAGE_HEIGHT;
inline constexpr float kCardGap           = Layout::CARD_GAP;
inline constexpr float kMargin            = Layout::LIST_PAD_HORZ;
inline constexpr float kActionStripWidth  = Layout::CARD_ACTION_WIDTH;

// Segoe Fluent Icons / Segoe MDL2 Assets Codepoints (1:1 LiteClip-main)
namespace FluentIcons {
    inline constexpr wchar_t Close[]          = L"\xE8BB"; // × 关闭
    inline constexpr wchar_t HistoryTab[]     = L"\xF0E3"; // 剪切板历史列表图标
    inline constexpr wchar_t HistoryClock[]   = L"\xE81C"; // 历史时钟图标
    inline constexpr wchar_t PinUnpinned[]    = L"\xE718"; // 空心/常规图钉
    inline constexpr wchar_t PinPinned[]      = L"\xE840"; // 固定态图钉
    inline constexpr wchar_t PlainText[]      = L"\xE8A5"; // 纯文本粘贴图标
    inline constexpr wchar_t DeleteTrash[]    = L"\xE74D"; // 删除垃圾桶图标
    inline constexpr wchar_t Copy[]           = L"\xE8C8"; // 复制图标（兼容旧引用）
    inline constexpr wchar_t HistoryEmpty[]   = L"\xF0E3"; // 空状态图标
} // namespace FluentIcons

// Windows 11 Fluent 2 Light Palette (1:1 LiteClip-main)
namespace Palette {
    inline constexpr D2D1_COLOR_F WindowBg            = { 0xF4 / 255.0f, 0xF5 / 255.0f, 0xF7 / 255.0f, 1.0f }; // #F4F5F7
    inline constexpr D2D1_COLOR_F CardBg              = { 1.0f,          1.0f,          1.0f,          1.0f }; // #FFFFFF
    inline constexpr D2D1_COLOR_F CardHoverBg         = { 0xFC / 255.0f, 0xFD / 255.0f, 0xFE / 255.0f, 1.0f }; // #FCFDFE
    inline constexpr D2D1_COLOR_F CardSelectedBg      = { 0xF4 / 255.0f, 0xF8 / 255.0f, 0xFD / 255.0f, 1.0f }; // #F4F8FD
    inline constexpr D2D1_COLOR_F CardSelectedHoverBg = { 0xEE / 255.0f, 0xF5 / 255.0f, 0xFC / 255.0f, 1.0f }; // #EEF5FC
    inline constexpr D2D1_COLOR_F CardBorder          = { 0.0f,          0.0f,          0.0f,          0.058f };
    inline constexpr D2D1_COLOR_F CardHoverBorder     = { 0.0f,          0.0f,          0.0f,          0.115f };
    inline constexpr D2D1_COLOR_F CardSelectedBorder  = { 0x00 / 255.0f, 0x67 / 255.0f, 0xC0 / 255.0f, 0.24f };
    inline constexpr D2D1_COLOR_F CardShadow          = { 0.0f,          0.0f,          0.0f,          0.032f };
    inline constexpr D2D1_COLOR_F NavTrackBg          = { 0.0f,          0.0f,          0.0f,          0.052f };
    inline constexpr D2D1_COLOR_F NavActivePillBg     = { 1.0f,          1.0f,          1.0f,          1.0f };
    inline constexpr D2D1_COLOR_F NavActivePillBorder = { 0.0f,          0.0f,          0.0f,          0.06f };
    inline constexpr D2D1_COLOR_F SlideDeleteHover    = { 0xFD / 255.0f, 0xE7 / 255.0f, 0xE9 / 255.0f, 1.0f }; // #FDE7E9
    inline constexpr D2D1_COLOR_F TextPrimary         = { 0x1F / 255.0f, 0x23 / 255.0f, 0x28 / 255.0f, 1.0f }; // #1F2328
    inline constexpr D2D1_COLOR_F TextSecondary       = { 0x63 / 255.0f, 0x68 / 255.0f, 0x70 / 255.0f, 1.0f }; // #636870
    inline constexpr D2D1_COLOR_F TextMuted           = { 0x91 / 255.0f, 0x96 / 255.0f, 0x9E / 255.0f, 1.0f }; // #91969E
    inline constexpr D2D1_COLOR_F AccentBlue          = { 0x00 / 255.0f, 0x67 / 255.0f, 0xC0 / 255.0f, 1.0f }; // #0067C0
    inline constexpr D2D1_COLOR_F AccentBlueSubtle    = { 0x00 / 255.0f, 0x67 / 255.0f, 0xC0 / 255.0f, 0.09f };
    inline constexpr D2D1_COLOR_F PinnedBadgeIdle     = { 0x00 / 255.0f, 0x67 / 255.0f, 0xC0 / 255.0f, 0.68f };
    inline constexpr D2D1_COLOR_F DangerRed           = { 0xC4 / 255.0f, 0x2B / 255.0f, 0x1C / 255.0f, 1.0f }; // #C42B1C
    inline constexpr D2D1_COLOR_F SubtleHoverFill     = { 0.0f,          0.0f,          0.0f,          0.048f };
    inline constexpr D2D1_COLOR_F ActionHoverFill     = { 0.0f,          0.0f,          0.0f,          0.065f };
    inline constexpr D2D1_COLOR_F CloseHoverBg        = { 0xE8 / 255.0f, 0x11 / 255.0f, 0x23 / 255.0f, 0.12f };
    inline constexpr D2D1_COLOR_F ScrollbarThumb      = { 0x5C / 255.0f, 0x61 / 255.0f, 0x68 / 255.0f, 0.36f };
    inline constexpr D2D1_COLOR_F DividerLine         = { 0.0f,          0.0f,          0.0f,          0.06f };
    inline constexpr D2D1_COLOR_F ImagePlaceholder    = { 0xF2 / 255.0f, 0xF4 / 255.0f, 0xF7 / 255.0f, 1.0f };
    inline constexpr D2D1_COLOR_F TooltipBg           = { 0xF9 / 255.0f, 0xFA / 255.0f, 0xFC / 255.0f, 0.96f }; // #F9FAFC
    inline constexpr D2D1_COLOR_F TooltipBorder       = { 0.0f,          0.0f,          0.0f,          0.12f };
    inline constexpr D2D1_COLOR_F TooltipShadow       = { 0.0f,          0.0f,          0.0f,          0.16f };
    inline constexpr D2D1_COLOR_F TooltipText         = { 0x1C / 255.0f, 0x1E / 255.0f, 0x21 / 255.0f, 1.0f };  // #1C1E21
} // namespace Palette

// ============================================================================
// Theme-Aware Fluent 2 Palette (Light & Dark + Acrylic/Blur/Mica Support)
// ============================================================================
struct ClipboardThemePalette {
    bool is_dark = false;
    bool translucent_glass = false;
    float window_corner_radius = 8.0f;
    ColorRgba window_tint{};
    D2D1_COLOR_F window_border{};
    D2D1_COLOR_F card_bg{};
    D2D1_COLOR_F card_hover_bg{};
    D2D1_COLOR_F card_selected_bg{};
    D2D1_COLOR_F card_selected_hover_bg{};
    D2D1_COLOR_F card_border{};
    D2D1_COLOR_F card_hover_border{};
    D2D1_COLOR_F card_selected_border{};
    D2D1_COLOR_F card_shadow{};
    D2D1_COLOR_F nav_track_bg{};
    D2D1_COLOR_F nav_track_border{};
    D2D1_COLOR_F nav_active_pill_bg{};
    D2D1_COLOR_F nav_active_pill_border{};
    D2D1_COLOR_F tab_active_bg{};
    D2D1_COLOR_F tab_hover_bg{};
    D2D1_COLOR_F tab_active_text{};
    D2D1_COLOR_F tab_inactive_text{};
    D2D1_COLOR_F slide_delete_hover{};
    D2D1_COLOR_F close_hover_bg{};
    D2D1_COLOR_F text_primary{};
    D2D1_COLOR_F text_secondary{};
    D2D1_COLOR_F text_muted{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F accent_subtle{};
    D2D1_COLOR_F pinned_badge_idle{};
    D2D1_COLOR_F danger_red{};
    D2D1_COLOR_F subtle_hover_fill{};
    D2D1_COLOR_F action_hover_fill{};
    D2D1_COLOR_F scrollbar_thumb{};
    D2D1_COLOR_F scrollbar_thumb_hover{};
    D2D1_COLOR_F scrollbar_thumb_dragging{};
    D2D1_COLOR_F divider_line{};
    D2D1_COLOR_F image_placeholder{};
    D2D1_COLOR_F tooltip_bg{};
    D2D1_COLOR_F tooltip_border{};
    D2D1_COLOR_F tooltip_shadow{};
    D2D1_COLOR_F tooltip_text{};
};

[[nodiscard]] inline ClipboardThemePalette ResolveClipboardThemePalette(
    const core::ResolvedTheme& theme,
    bool backdrop_active) noexcept {
    ClipboardThemePalette p{};
    p.is_dark = theme.is_dark_mode;
    p.window_corner_radius = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
    p.window_tint = core::ThemeManager::ResolveWindowSurfaceTint(
        theme, core::ShellSurfaceKind::Plugin, backdrop_active, /*elevated_flyout=*/false);

    const bool blur_glass = core::ThemeManager::IsGlassStyleActive(theme, backdrop_active);
    const bool win11_acrylic =
        !blur_glass && core::ThemeManager::IsBackdropTranslucent(theme, backdrop_active);
    p.translucent_glass = blur_glass || win11_acrylic;

    const ColorRgba acc_src = theme.is_dark_mode
        ? ((theme.accent_color.a > 0.0f) ? theme.accent_color : ColorRgba::FromHex("#4CC2FF"))
        : ((theme.accent_color.a > 0.0f) ? theme.accent_color : ColorRgba::FromHex("#0067C0"));
    p.accent = D2D1::ColorF(acc_src.r, acc_src.g, acc_src.b, 1.0f);

    if (!theme.is_dark_mode) {
        p.window_border          = { 0.0f, 0.0f, 0.0f, 0x14 / 255.0f }; // #00000014
        p.card_bg                = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.74f)
            : (win11_acrylic ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.90f) : Palette::CardBg);
        p.card_hover_bg          = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.84f)
            : (win11_acrylic ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f) : Palette::CardHoverBg);
        p.card_selected_bg       = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.88f)
            : (win11_acrylic ? Palette::CardSelectedBg : Palette::CardBg);
        p.card_selected_hover_bg = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.93f)
            : (win11_acrylic ? Palette::CardSelectedHoverBg : Palette::CardHoverBg);
        p.card_border            = blur_glass
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0x0E / 255.0f)
            : Palette::CardBorder;
        p.card_hover_border      = blur_glass
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0x18 / 255.0f)
            : Palette::CardHoverBorder;
        p.card_selected_border   = blur_glass
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0x1E / 255.0f)
            : (win11_acrylic ? Palette::CardSelectedBorder : Palette::CardHoverBorder);
        p.card_shadow            = Palette::CardShadow;
        p.nav_track_bg           = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.40f)
            : Palette::NavTrackBg;
        p.nav_track_border       = p.card_border;
        p.nav_active_pill_bg     = blur_glass ? p.card_selected_bg : Palette::NavActivePillBg;
        p.nav_active_pill_border = blur_glass ? p.card_hover_border : Palette::NavActivePillBorder;
        p.tab_active_bg          = { acc_src.r, acc_src.g, acc_src.b, 0.14f };
        p.tab_hover_bg           = Palette::SubtleHoverFill;
        p.tab_active_text        = p.accent;
        p.tab_inactive_text      = Palette::TextSecondary;
        p.slide_delete_hover     = Palette::SlideDeleteHover;
        p.close_hover_bg         = Palette::CloseHoverBg;
        p.text_primary           = Palette::TextPrimary;
        p.text_secondary         = Palette::TextSecondary;
        p.text_muted             = Palette::TextMuted;
        p.accent_subtle          = { acc_src.r, acc_src.g, acc_src.b, 0.09f };
        p.pinned_badge_idle      = { acc_src.r, acc_src.g, acc_src.b, 0.68f };
        p.danger_red             = Palette::DangerRed;
        p.subtle_hover_fill      = blur_glass
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.055f)
            : Palette::SubtleHoverFill;
        p.action_hover_fill      = blur_glass
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.068f)
            : Palette::ActionHoverFill;
        p.scrollbar_thumb        = Palette::ScrollbarThumb;
        p.scrollbar_thumb_hover  = { 0x5C / 255.0f, 0x61 / 255.0f, 0x68 / 255.0f, 0.52f };
        p.scrollbar_thumb_dragging = { 0x4A / 255.0f, 0x4F / 255.0f, 0x56 / 255.0f, 0.70f };
        p.divider_line           = Palette::DividerLine;
        p.image_placeholder      = blur_glass
            ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.045f)
            : Palette::ImagePlaceholder;
        p.tooltip_bg             = { 0xF9 / 255.0f, 0xFA / 255.0f, 0xFC / 255.0f, 0.96f }; // #F9FAFC
        p.tooltip_border         = { 0.0f, 0.0f, 0.0f, 0.12f };
        p.tooltip_shadow         = Palette::TooltipShadow;
        p.tooltip_text           = { 0x1C / 255.0f, 0x1E / 255.0f, 0x21 / 255.0f, 1.0f };  // #1C1E21
    } else {
        p.window_border          = { 1.0f, 1.0f, 1.0f, 0x19 / 255.0f }; // #FFFFFF19
        p.card_bg                = blur_glass
            ? D2D1::ColorF(16.0f / 255.0f, 18.0f / 255.0f, 22.0f / 255.0f, 0.34f)
            : (win11_acrylic
                   ? D2D1::ColorF(50.0f / 255.0f, 51.0f / 255.0f, 57.0f / 255.0f, 0.83f)
                   : D2D1_COLOR_F{ 0.19f, 0.195f, 0.21f, 1.0f });
        p.card_hover_bg          = blur_glass
            ? D2D1::ColorF(26.0f / 255.0f, 28.0f / 255.0f, 34.0f / 255.0f, 0.40f)
            : (win11_acrylic
                   ? D2D1::ColorF(58.0f / 255.0f, 60.0f / 255.0f, 67.0f / 255.0f, 0.90f)
                   : D2D1_COLOR_F{ 0.22f, 0.225f, 0.245f, 1.0f });
        p.card_selected_bg       = blur_glass
            ? D2D1::ColorF(32.0f / 255.0f, 34.0f / 255.0f, 40.0f / 255.0f, 0.44f)
            : (win11_acrylic
                   ? D2D1::ColorF(62.0f / 255.0f, 64.0f / 255.0f, 72.0f / 255.0f, 0.95f)
                   : D2D1_COLOR_F{ 0.23f, 0.235f, 0.255f, 1.0f });
        p.card_selected_hover_bg = blur_glass
            ? D2D1::ColorF(40.0f / 255.0f, 42.0f / 255.0f, 48.0f / 255.0f, 0.48f)
            : (win11_acrylic
                   ? D2D1::ColorF(68.0f / 255.0f, 70.0f / 255.0f, 78.0f / 255.0f, 0.97f)
                   : D2D1_COLOR_F{ 0.25f, 0.255f, 0.275f, 1.0f });
        p.card_border            = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0x16 / 255.0f)             // #FFFFFF16
            : D2D1_COLOR_F{ 1.0f, 1.0f, 1.0f, 0.085f };
        p.card_hover_border      = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0x24 / 255.0f)             // #FFFFFF24
            : D2D1_COLOR_F{ 1.0f, 1.0f, 1.0f, 0.14f };
        p.card_selected_border   = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0x2C / 255.0f)             // #FFFFFF2C
            : D2D1_COLOR_F{ 1.0f, 1.0f, 1.0f, 0.18f };
        p.card_shadow            = { 0.0f, 0.0f, 0.0f, 0.22f };
        p.nav_track_bg           = blur_glass
            ? D2D1::ColorF(16.0f / 255.0f, 18.0f / 255.0f, 22.0f / 255.0f, 0.28f)
            : D2D1_COLOR_F{ 0.0f, 0.0f, 0.0f, 0.22f };
        p.nav_track_border       = p.card_border;
        p.nav_active_pill_bg     = p.card_selected_bg;
        p.nav_active_pill_border = p.card_hover_border;
        p.tab_active_bg          = { acc_src.r, acc_src.g, acc_src.b, 0.22f };
        p.tab_hover_bg           = { 1.0f, 1.0f, 1.0f, 0.075f };
        p.tab_active_text        = p.accent;
        p.tab_inactive_text      = { 0xA8 / 255.0f, 0xAE / 255.0f, 0xB8 / 255.0f, 1.0f };
        p.slide_delete_hover     = { 0xFF / 255.0f, 0x4D / 255.0f, 0x4F / 255.0f, 0.24f };
        p.close_hover_bg         = { 0xE8 / 255.0f, 0x11 / 255.0f, 0x23 / 255.0f, 0.24f };
        p.text_primary           = { 0xF5 / 255.0f, 0xF6 / 255.0f, 0xF8 / 255.0f, 1.0f };
        p.text_secondary         = { 0xAD / 255.0f, 0xB3 / 255.0f, 0xBD / 255.0f, 1.0f };
        p.text_muted             = { 0x7A / 255.0f, 0x81 / 255.0f, 0x8C / 255.0f, 1.0f };
        p.accent_subtle          = { acc_src.r, acc_src.g, acc_src.b, 0.18f };
        p.pinned_badge_idle      = { acc_src.r, acc_src.g, acc_src.b, 0.78f };
        p.danger_red             = { 0xFF / 255.0f, 0x6B / 255.0f, 0x6B / 255.0f, 1.0f };
        p.subtle_hover_fill      = { 1.0f, 1.0f, 1.0f, 0.075f };
        p.action_hover_fill      = blur_glass
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f)
            : D2D1_COLOR_F{ 1.0f, 1.0f, 1.0f, 0.095f };
        p.scrollbar_thumb        = { 1.0f, 1.0f, 1.0f, 0.30f };
        p.scrollbar_thumb_hover  = { 1.0f, 1.0f, 1.0f, 0.48f };
        p.scrollbar_thumb_dragging = { 1.0f, 1.0f, 1.0f, 0.68f };
        p.divider_line           = { 1.0f, 1.0f, 1.0f, 0.085f };
        p.image_placeholder      = { 1.0f, 1.0f, 1.0f, 0.065f };
        p.tooltip_bg             = { 0x2B / 255.0f, 0x2F / 255.0f, 0x36 / 255.0f, 0.96f }; // #2B2F36
        p.tooltip_border         = { 1.0f, 1.0f, 1.0f, 0.14f };
        p.tooltip_shadow         = Palette::TooltipShadow;
        p.tooltip_text           = { 0xF3 / 255.0f, 0xF5 / 255.0f, 0xF8 / 255.0f, 1.0f };  // #F3F5F8
    }

    return p;
}

// Localized UI Strings (1:1 LiteClip-main)
struct ClipLocalizedStrings {
    const wchar_t* localeName;
    const wchar_t* fallbackFontFamily;
    const wchar_t* appTitle;
    const wchar_t* tabHistory;
    const wchar_t* tabPinned;
    const wchar_t* clearAll;
    const wchar_t* emptyHint;
    const wchar_t* emptyHistoryHint;
    const wchar_t* emptyPinnedHint;
    const wchar_t* pinItem;
    const wchar_t* unpinItem;
    const wchar_t* plainTextPaste;
    const wchar_t* deleteItem;
    const wchar_t* filesPrefix;
    const wchar_t* imgPreviewUnavailable;
    const wchar_t* screenshotPrefix;
};

namespace ClipI18n {
    inline constexpr ClipLocalizedStrings kStringsZhCN{
        L"zh-CN",
        L"Microsoft YaHei UI",
        L"剪切板",
        L"历史记录",
        L"已固定",
        L"全部清除",
        L"暂无剪切板记录",
        L"暂无剪切板记录",
        L"暂无剪切板记录",
        L"固定",
        L"取消固定",
        L"粘贴为纯文本",
        L"删除",
        L"[文件] ",
        L"[图片预览不可用]",
        L"截图_",
    };

    inline constexpr ClipLocalizedStrings kStringsEnUS{
        L"en-US",
        L"Segoe UI",
        L"Clipboard",
        L"History",
        L"Pinned",
        L"Clear all",
        L"No clipboard history",
        L"No clipboard history",
        L"No clipboard history",
        L"Pin",
        L"Unpin",
        L"Paste as plain text",
        L"Delete",
        L"[Files] ",
        L"[Image preview unavailable]",
        L"Screenshot_",
    };

    inline constexpr ClipLocalizedStrings kStringsZhTW{
        L"zh-TW",
        L"Microsoft JhengHei UI",
        L"剪貼簿",
        L"歷程記錄",
        L"已釘選",
        L"全部清除",
        L"暫無剪貼簿記錄",
        L"暫無剪貼簿記錄",
        L"暫無剪貼簿記錄",
        L"釘選",
        L"取消釘選",
        L"貼上為純文字",
        L"刪除",
        L"[檔案] ",
        L"[圖片預覽不可用]",
        L"截圖_",
    };

    [[nodiscard]] inline const ClipLocalizedStrings& Get() noexcept {
        const Language lang = I18n::GetLanguage();
        if (lang == Language::EnUS) {
            return kStringsEnUS;
        }
        return (lang == Language::ZhTW) ? kStringsZhTW : kStringsZhCN;
    }
} // namespace ClipI18n

} // namespace liteshell::plugins::clipboard
