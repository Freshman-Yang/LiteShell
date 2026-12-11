#pragma once

#include "core/render/BrushAndFontCache.h"

namespace liteshell::modules::file_manager {

// Unified Fluent 2 surface hierarchy for FileExplorerWindow and all child views:
//   Tier 0 (Title Chrome)     : Top Tab strip background (signature translucent glass in "blur"
//                               mode; Mica-inspired neutral strip in "win11" mode).
//   Tier 1 (Toolbar & Footer) : Active tab + Address/Breadcrumb bar + Command bar + Recycle action
//                               bar (one seamless elevated deck) paired with an anchored status footer.
//   Tier 2 (Workspace Body)   : Full horizontal body band (Left Navigation Sidebar + Center Content
//                               Canvas + Right Preview Pane) sharing cohesive frosted density so
//                               horizontally aligned panes read as one continuous workspace.
struct ExplorerSurfacePalette {
    bool is_glass_mode{false};
    bool is_dark_mode{true};

    // Tier 2a: Left navigation sidebar (harmonized workspace side-pane, symmetric with preview_canvas)
    ColorRgba nav_sidebar{};

    // Tier 1: Seamless Active Tab + Address Bar + Command Bar (+ Recycle action bar) deck
    ColorRgba toolbar_deck{};

    // Address / Breadcrumb input well inside toolbar_deck
    ColorRgba address_well{};
    ColorRgba address_well_hover{};

    // Tier 2: Main workspace canvas (FileListViewport, ThisPcDrivesView, RecycleBinView)
    ColorRgba content_canvas{};

    // Details column header bar overlay inside FileListViewport / RecycleBinView
    ColorRgba details_header{};

    // Tier 2b: Right Preview Pane (harmonized workspace companion) & its bottom metadata footer
    ColorRgba preview_canvas{};
    ColorRgba preview_meta_footer{};

    // Anchored bottom status bar
    ColorRgba status_bar{};

    template <typename PaintCtxT>
    [[nodiscard]] static ExplorerSurfacePalette ResolveForContext(const PaintCtxT& ctx) noexcept {
        return ctx.force_opaque_surface
            ? Resolve(ctx.brushes, /*glass_override_valid=*/true, /*glass_override=*/false)
            : Resolve(ctx.brushes);
    }

    [[nodiscard]] static ExplorerSurfacePalette Resolve(
        const core::BrushAndFontCache* brushes,
        bool glass_override_valid = false,
        bool glass_override = false) noexcept {
        ExplorerSurfacePalette p{};
        if (brushes == nullptr) {
            return p;
        }

        const ColorRgba bg_pri = brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
        const ColorRgba bg_surf = brushes->GetBrushColor(ThemeBrushRole::BgSurface);
        const ColorRgba bg_elev = brushes->GetBrushColor(ThemeBrushRole::BgElevated);
        const ColorRgba txt_pri = brushes->GetBrushColor(ThemeBrushRole::TextPrimary);

        p.is_dark_mode = (txt_pri.r > 0.5f);
        p.is_glass_mode = glass_override_valid ? glass_override : (bg_pri.a < 0.95f);

        if (p.is_glass_mode) {
            // In "blur" mode, FileExplorerWindow paints root_tint across the whole window:
            //   Dark : #1C1D22 @ 0.30   |   Light : #F1F3F7 @ 0.42
            // Balanced elevation & density ladder:
            //   - Tab strip stays airy shell glass (30% dark / 42% light)
            //   - Left nav sits clearly between shell glass and main canvas (45% dark / 58% light)
            //     so it never feels like a raw cutout OR merges flatly into the file list
            //   - Center workspace is the calmest, highest-legibility focal canvas (59% dark / 77% light)
            //   - Toolbar deck & status bar cleanly frame top and bottom without opacity cliffs
            if (p.is_dark_mode) {
                // Effective over #1C1D22 @ 0.30:
                //   toolbar_deck   -> ~#25272E @ 0.54 (lifted frosted chrome deck)
                //   nav_sidebar    -> ~#1E1F26 @ 0.45 (distinct airy side-rail, never raw cutout)
                //   content_canvas -> ~#15161B @ 0.59 (deepest calm focal workspace)
                //   preview_canvas -> ~#1C1E25 @ 0.50 (distinct secondary companion panel)
                //   status_bar     -> ~#1D1F26 @ 0.52 (balanced anchored footer)
                p.toolbar_deck        = ColorRgba{0.165f, 0.173f, 0.204f, 0.34f};
                p.address_well        = ColorRgba{0.0f,   0.0f,   0.0f,   0.22f};
                p.address_well_hover  = ColorRgba{0.0f,   0.0f,   0.0f,   0.13f};
                p.nav_sidebar         = ColorRgba{0.129f, 0.137f, 0.169f, 0.22f};
                p.content_canvas      = ColorRgba{0.071f, 0.075f, 0.094f, 0.42f};
                p.details_header      = ColorRgba{1.0f,   1.0f,   1.0f,   0.025f};
                p.preview_canvas      = ColorRgba{0.114f, 0.122f, 0.153f, 0.28f};
                p.preview_meta_footer = ColorRgba{1.0f,   1.0f,   1.0f,   0.028f};
                p.status_bar          = ColorRgba{0.118f, 0.125f, 0.157f, 0.32f};
            } else {
                // Effective over #F1F3F7 @ 0.42:
                //   toolbar_deck   -> ~#F8FAFC @ 0.68 (bright lifted frosted deck)
                //   nav_sidebar    -> ~#EEF1F6 @ 0.58 (cool mist side-rail, distinct from white canvas)
                //   content_canvas -> ~#FCFDFF @ 0.77 (crisp bright primary workspace)
                //   preview_canvas -> ~#F3F5F9 @ 0.64 (soft cool companion panel)
                //   status_bar     -> ~#F2F4F8 @ 0.66 (balanced anchored footer)
                p.toolbar_deck        = ColorRgba{0.992f, 0.994f, 1.0f,   0.44f};
                p.address_well        = ColorRgba{1.0f,   1.0f,   1.0f,   0.58f};
                p.address_well_hover  = ColorRgba{1.0f,   1.0f,   1.0f,   0.76f};
                p.nav_sidebar         = ColorRgba{0.914f, 0.929f, 0.957f, 0.28f};
                p.content_canvas      = ColorRgba{1.0f,   1.0f,   1.0f,   0.60f};
                p.details_header      = ColorRgba{0.0f,   0.0f,   0.0f,   0.022f};
                p.preview_canvas      = ColorRgba{0.957f, 0.965f, 0.980f, 0.38f};
                p.preview_meta_footer = ColorRgba{0.0f,   0.0f,   0.0f,   0.024f};
                p.status_bar          = ColorRgba{0.953f, 0.961f, 0.976f, 0.42f};
            }
        } else {
            // "win11" style & per-window opaque fallback (including occlusion-suppressed windows
            // while global BrushAndFontCache remains in translucent "blur" mode): crisp opaque Fluent 2.
            const bool brushes_opaque = (bg_pri.a >= 0.95f);
            if (p.is_dark_mode) {
                p.content_canvas      = brushes_opaque ? bg_pri  : ColorRgba::FromHex("#191919");
                p.toolbar_deck        = brushes_opaque ? bg_surf : ColorRgba::FromHex("#2C2C2C");
                p.address_well        = brushes_opaque ? bg_elev : ColorRgba::FromHex("#353535");
                p.address_well_hover  = p.address_well;
                p.nav_sidebar         = ColorRgba::FromHex("#222224");
                p.details_header      = ColorRgba{1.0f, 1.0f, 1.0f, 0.020f};
                p.preview_canvas      = ColorRgba::FromHex("#202022");
                p.preview_meta_footer = ColorRgba::FromHex("#27272A");
                p.status_bar          = ColorRgba::FromHex("#222224");
            } else {
                p.content_canvas      = brushes_opaque ? bg_pri  : ColorRgba::FromHex("#FFFFFF");
                p.toolbar_deck        = brushes_opaque ? bg_surf : ColorRgba::FromHex("#F8F8F8");
                p.address_well        = brushes_opaque ? bg_elev : ColorRgba::FromHex("#FDFDFD");
                p.address_well_hover  = p.address_well;
                p.nav_sidebar         = ColorRgba::FromHex("#F2F3F5");
                p.details_header      = ColorRgba{0.0f, 0.0f, 0.0f, 0.018f};
                p.preview_canvas      = ColorRgba::FromHex("#F7F8FA");
                p.preview_meta_footer = ColorRgba::FromHex("#F1F2F4");
                p.status_bar          = ColorRgba::FromHex("#F5F6F8");
            }
        }

        return p;
    }
};

} // namespace liteshell::modules::file_manager
