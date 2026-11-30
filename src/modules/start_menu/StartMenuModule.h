#pragma once

#include "core/bus/IShellModule.h"
#include "core/config/ThemeManager.h"

namespace liteshell::modules {

// ============================================================================
// Phase 5 Windows 11 Fluent Start Menu Layout Metrics & Surface Tints
// ============================================================================

struct StartMenuLayoutMetrics {
    inline static constexpr float kNominalPanelWidthDip = 640.0f;
    inline static constexpr float kNominalPanelHeightDip = 700.0f;
    inline static constexpr float kEdgeMarginDip = 12.0f;
    inline static constexpr float kHeaderHeightDip = 64.0f;
    inline static constexpr float kGridHorizontalMarginDip = 32.0f;
    inline static constexpr float kGridVerticalMarginDip = 24.0f;
    inline static constexpr float kGridTopMarginDip = 10.0f;
    inline static constexpr float kGridBottomMarginDip = 20.0f;
    inline static constexpr float kFooterHeightDip = 64.0f;

    inline static constexpr float kOpenSlideDistanceDip = 16.0f;
    inline static constexpr float kOpenAnimDurationMs = 170.0f;
    inline static constexpr float kCloseSlideDistanceDip = 12.0f;
    inline static constexpr float kCloseAnimDurationMs = 115.0f;
    inline static constexpr float kSubViewSlideDistanceDip = 18.0f;
    inline static constexpr float kSubViewAnimDurationMs = 160.0f;
};

struct StartMenuTwoToneTints {
    ColorRgba upper_sheet_tint{};
    ColorRgba footer_strip_tint{};
};

// Computes Windows 11 two-tone frosted-glass surface tints (translucent upper sheet +
// slightly deeper shaded 64 DIP footer strip; never opaque pure black).
[[nodiscard]] StartMenuTwoToneTints ResolveStartMenuTwoToneTints(
    const core::ResolvedTheme& theme,
    bool backdrop_succeeded) noexcept;

// Computes physical pixel bounds of the Start Menu flyout on a monitor (centered or
// left-aligned according to taskbar alignment, 12 DIP gap above expanded taskbar).
[[nodiscard]] RectI ComputeStartMenuPanelBoundsPx(
    const RectI& monitor_rect,
    const RectI& work_area_rect,
    uint32_t dpi,
    std::string_view taskbar_alignment,
    int32_t taskbar_height_dip) noexcept;

[[nodiscard]] std::unique_ptr<IShellModule> CreateStartMenuModule();

} // namespace liteshell::modules
