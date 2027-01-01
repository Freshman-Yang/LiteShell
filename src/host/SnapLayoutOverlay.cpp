#include "os/pch.h"
#include "host/SnapLayoutOverlay.h"
#include "os/system/UiAccessClient.h"

namespace liteshell::host {

namespace {

constexpr wchar_t kSnapOverlayWindowClass[] = L"LiteShell_SnapLayoutOverlayWnd";
constexpr wchar_t kSnapPreviewWindowClass[] = L"LiteShell_SnapZonePreviewWnd";

constexpr UINT kDragPollIntervalMs = 16u;
constexpr float kDragActivationThresholdDip = 8.0f;

// Stage 1: Clean frosted-glass top control pill (4 DIP grid: 8 + 4 + 8 = 20 DIP height)
constexpr float kPillWidthDip = 156.0f;
constexpr float kPillHeightDip = 20.0f;
constexpr float kPillTopOffsetDip = 6.0f;
constexpr float kPillIndicatorWidthDip = 44.0f;
constexpr float kPillIndicatorHeightDip = 4.0f;
constexpr float kPillExpandHalfWidthDip = 96.0f;
constexpr float kPillExpandBottomDip = 30.0f;

// Stage 2: Balanced layout option diagrams with concentric corner geometry
constexpr size_t kPresetGroupCount = 5;
constexpr float kBarTopOffsetDip = 8.0f;
constexpr float kBarOuterPadDip = 12.0f;
constexpr float kGroupGapDip = 10.0f;
constexpr float kGroupInnerPadDip = 4.0f;
constexpr float kZoneSeamGapDip = 3.0f;
constexpr float kGroupCornerRadiusDip = 6.5f;
constexpr float kZoneCornerRadiusDip = 3.5f; // Concentric: 6.5 ~= 3.5 + 3.0/4.0
constexpr float kKeepOpenMarginDip = 18.0f;

// 3:2 balanced screen diagram proportions (80x52 landscape -> 464x76 bar; 56x76 portrait -> 344x100 bar)
constexpr float kLandscapeGroupWDip = 80.0f;
constexpr float kLandscapeGroupHDip = 52.0f;
constexpr float kPortraitGroupWDip = 56.0f;
constexpr float kPortraitGroupHDip = 76.0f;

// Target zone preview inset on desktop & screen-edge snap bands
constexpr float kZonePreviewInsetDip = 8.0f;
constexpr float kTopMaximizeBandDip = 3.0f;
constexpr float kTopMaximizeSlopDip = 8.0f;
constexpr float kSideEdgeSnapBandDip = 8.0f;
constexpr float kSideEdgeSnapSlopDip = 8.0f;

struct SnapLayoutPreset {
    uint8_t zone_count{0};
    std::array<RectF, 4> zones{};
};

constexpr float kOneThird = 1.0f / 3.0f;
constexpr float kTwoThirds = 2.0f / 3.0f;

// 5 classic layouts for landscape displays (50:50, 65:35, Left1+Right2, 3-Columns, 2x2)
constexpr std::array<SnapLayoutPreset, kPresetGroupCount> kLandscapePresets{{
    {2, {RectF{0.0f, 0.0f, 0.5f, 1.0f}, RectF{0.5f, 0.0f, 1.0f, 1.0f}, {}, {}}},
    {2, {RectF{0.0f, 0.0f, 0.65f, 1.0f}, RectF{0.65f, 0.0f, 1.0f, 1.0f}, {}, {}}},
    {3, {RectF{0.0f, 0.0f, 0.5f, 1.0f}, RectF{0.5f, 0.0f, 1.0f, 0.5f}, RectF{0.5f, 0.5f, 1.0f, 1.0f}, {}}},
    {3, {RectF{0.0f, 0.0f, kOneThird, 1.0f}, RectF{kOneThird, 0.0f, kTwoThirds, 1.0f}, RectF{kTwoThirds, 0.0f, 1.0f, 1.0f}, {}}},
    {4, {RectF{0.0f, 0.0f, 0.5f, 0.5f}, RectF{0.5f, 0.0f, 1.0f, 0.5f}, RectF{0.0f, 0.5f, 0.5f, 1.0f}, RectF{0.5f, 0.5f, 1.0f, 1.0f}}},
}};

// 5 ergonomic layouts for portrait displays (Surface Pro 11 vertical tablet orientation)
constexpr std::array<SnapLayoutPreset, kPresetGroupCount> kPortraitPresets{{
    {2, {RectF{0.0f, 0.0f, 1.0f, 0.5f}, RectF{0.0f, 0.5f, 1.0f, 1.0f}, {}, {}}},
    {2, {RectF{0.0f, 0.0f, 1.0f, 0.65f}, RectF{0.0f, 0.65f, 1.0f, 1.0f}, {}, {}}},
    {3, {RectF{0.0f, 0.0f, 1.0f, 0.5f}, RectF{0.0f, 0.5f, 0.5f, 1.0f}, RectF{0.5f, 0.5f, 1.0f, 1.0f}, {}}},
    {3, {RectF{0.0f, 0.0f, 1.0f, kOneThird}, RectF{0.0f, kOneThird, 1.0f, kTwoThirds}, RectF{0.0f, kTwoThirds, 1.0f, 1.0f}, {}}},
    {4, {RectF{0.0f, 0.0f, 0.5f, 0.5f}, RectF{0.5f, 0.0f, 1.0f, 0.5f}, RectF{0.0f, 0.5f, 0.5f, 1.0f}, RectF{0.5f, 0.5f, 1.0f, 1.0f}}},
}};

SnapLayoutOverlay* g_active_overlay = nullptr;

[[nodiscard]] const std::array<SnapLayoutPreset, kPresetGroupCount>& GetPresets(bool is_portrait) noexcept {
    return is_portrait ? kPortraitPresets : kLandscapePresets;
}

[[nodiscard]] SizeF ComputeExpandedBarSizeDip(bool is_portrait) noexcept {
    const float gw = is_portrait ? kPortraitGroupWDip : kLandscapeGroupWDip;
    const float gh = is_portrait ? kPortraitGroupHDip : kLandscapeGroupHDip;
    const float total_w =
        kBarOuterPadDip * 2.0f +
        static_cast<float>(kPresetGroupCount) * gw +
        static_cast<float>(kPresetGroupCount - 1) * kGroupGapDip;
    const float total_h = kBarOuterPadDip * 2.0f + gh;
    return SizeF{total_w, total_h};
}

struct ExpandedBarLayout {
    float scale{1.0f};
    float outer_pad{kBarOuterPadDip};
    float group_gap{kGroupGapDip};
    float group_w{kLandscapeGroupWDip};
    float group_h{kLandscapeGroupHDip};
    float group_inner_pad{kGroupInnerPadDip};
    float zone_seam_gap{kZoneSeamGapDip};
    float group_corner_radius{kGroupCornerRadiusDip};
    float zone_corner_radius{kZoneCornerRadiusDip};
    SizeF bar_size{};
};

[[nodiscard]] ExpandedBarLayout ComputeExpandedBarLayoutDip(
    bool is_portrait,
    float max_width_dip) noexcept {
    const SizeF nominal = ComputeExpandedBarSizeDip(is_portrait);
    ExpandedBarLayout lo{};
    if (max_width_dip > 1.0f && max_width_dip < nominal.width) {
        lo.scale = std::clamp(max_width_dip / nominal.width, 0.25f, 1.0f);
    }
    const float gw = is_portrait ? kPortraitGroupWDip : kLandscapeGroupWDip;
    const float gh = is_portrait ? kPortraitGroupHDip : kLandscapeGroupHDip;
    lo.outer_pad = kBarOuterPadDip * lo.scale;
    lo.group_gap = kGroupGapDip * lo.scale;
    lo.group_w = gw * lo.scale;
    lo.group_h = gh * lo.scale;
    lo.group_inner_pad = (std::max)(1.5f, kGroupInnerPadDip * lo.scale);
    lo.zone_seam_gap = (std::max)(1.5f, kZoneSeamGapDip * lo.scale);
    lo.group_corner_radius = (std::max)(2.5f, kGroupCornerRadiusDip * lo.scale);
    lo.zone_corner_radius = (std::max)(1.5f, kZoneCornerRadiusDip * lo.scale);
    lo.bar_size = SizeF{
        lo.outer_pad * 2.0f +
            static_cast<float>(kPresetGroupCount) * lo.group_w +
            static_cast<float>(kPresetGroupCount - 1) * lo.group_gap,
        lo.outer_pad * 2.0f + lo.group_h,
    };
    return lo;
}

[[nodiscard]] RectF ComputeGroupFrameRectDip(
    size_t group_idx,
    const ExpandedBarLayout& lo) noexcept {
    const float x = lo.outer_pad + static_cast<float>(group_idx) * (lo.group_w + lo.group_gap);
    const float y = lo.outer_pad;
    return RectF::FromXYWH(x, y, lo.group_w, lo.group_h);
}

[[nodiscard]] RectF ComputeSubZoneTileRectDip(
    const RectF& group_rc,
    const RectF& z,
    const ExpandedBarLayout& lo) noexcept {
    const RectF inner{
        group_rc.left + lo.group_inner_pad,
        group_rc.top + lo.group_inner_pad,
        group_rc.right - lo.group_inner_pad,
        group_rc.bottom - lo.group_inner_pad,
    };
    const float half_gap = lo.zone_seam_gap * 0.5f;
    const float l = inner.left + inner.Width() * z.left + (z.left > 0.001f ? half_gap : 0.0f);
    const float r = inner.left + inner.Width() * z.right - (z.right < 0.999f ? half_gap : 0.0f);
    const float t = inner.top + inner.Height() * z.top + (z.top > 0.001f ? half_gap : 0.0f);
    const float b = inner.top + inner.Height() * z.bottom - (z.bottom < 0.999f ? half_gap : 0.0f);
    return RectF{l, t, (std::max)(l + 2.0f, r), (std::max)(t + 2.0f, b)};
}

[[nodiscard]] ColorRgba BlendRgb(const ColorRgba& a, const ColorRgba& b, float t, float alpha) noexcept {
    const float k = std::clamp(t, 0.0f, 1.0f);
    return ColorRgba{
        a.r + (b.r - a.r) * k,
        a.g + (b.g - a.g) * k,
        a.b + (b.b - a.b) * k,
        alpha,
    };
}

[[nodiscard]] uint32_t PackPremultipliedBgra(const ColorRgba& c) noexcept {
    const float a = std::clamp(c.a, 0.0f, 1.0f);
    const auto a_byte = static_cast<uint32_t>(std::clamp(std::lround(a * 255.0f), 0L, 255L));
    const auto r_pre = static_cast<uint32_t>(std::clamp(std::lround(std::clamp(c.r, 0.0f, 1.0f) * a * 255.0f), 0L, 255L));
    const auto g_pre = static_cast<uint32_t>(std::clamp(std::lround(std::clamp(c.g, 0.0f, 1.0f) * a * 255.0f), 0L, 255L));
    const auto b_pre = static_cast<uint32_t>(std::clamp(std::lround(std::clamp(c.b, 0.0f, 1.0f) * a * 255.0f), 0L, 255L));
    return (a_byte << 24) | (r_pre << 16) | (g_pre << 8) | b_pre;
}

} // namespace

SnapLayoutOverlay::~SnapLayoutOverlay() noexcept {
    Shutdown();
}

void SnapLayoutOverlay::Initialize(
    core::RenderEngine* render_engine,
    core::BrushAndFontCache* brush_cache,
    core::ThemeManager* theme_manager,
    os::WorkAreaManager* work_area_mgr) noexcept {
    render_engine_ = render_engine;
    brush_cache_ = brush_cache;
    theme_manager_ = theme_manager;
    work_area_mgr_ = work_area_mgr;
    g_active_overlay = this;
}

void SnapLayoutOverlay::Shutdown() noexcept {
    TeardownSessionAndReleaseGpu();
    DestroyZonePreview();
    pill_surface_.Shutdown();
    pill_window_.Destroy();
    surface_.Shutdown();
    Destroy();
    if (g_active_overlay == this) {
        g_active_overlay = nullptr;
    }
    work_area_mgr_ = nullptr;
    theme_manager_ = nullptr;
    brush_cache_ = nullptr;
    render_engine_ = nullptr;
}

RectI SnapLayoutOverlay::ComputeZonePixelRect(
    const RectI& work_area,
    const RectF& zone_ratio) noexcept {
    if (work_area.IsEmpty()) {
        return {};
    }
    const int32_t w = work_area.Width();
    const int32_t h = work_area.Height();

    const int32_t left = (zone_ratio.left <= 0.0001f)
        ? work_area.left
        : (work_area.left + static_cast<int32_t>(std::lround(static_cast<double>(w) * zone_ratio.left)));
    const int32_t right = (zone_ratio.right >= 0.9999f)
        ? work_area.right
        : (work_area.left + static_cast<int32_t>(std::lround(static_cast<double>(w) * zone_ratio.right)));
    const int32_t top = (zone_ratio.top <= 0.0001f)
        ? work_area.top
        : (work_area.top + static_cast<int32_t>(std::lround(static_cast<double>(h) * zone_ratio.top)));
    const int32_t bottom = (zone_ratio.bottom >= 0.9999f)
        ? work_area.bottom
        : (work_area.top + static_cast<int32_t>(std::lround(static_cast<double>(h) * zone_ratio.bottom)));

    return RectI{left, top, (std::max)(left + 1, right), (std::max)(top + 1, bottom)};
}

void SnapLayoutOverlay::BeginWindowDrag(
    HWND dragged_hwnd,
    PointI start_cursor_pt,
    const RectI& start_window_rect,
    HMONITOR start_monitor,
    bool started_zoomed_or_snapped) noexcept {
    TeardownSessionAndReleaseGpu();

    if (dragged_hwnd == nullptr || !::IsWindow(dragged_hwnd) || render_engine_ == nullptr) {
        return;
    }

    drag_hwnd_ = dragged_hwnd;
    drag_thread_id_ = ::GetWindowThreadProcessId(dragged_hwnd, nullptr);
    drag_start_monitor_ = start_monitor;
    drag_start_cursor_pt_ = start_cursor_pt;
    drag_start_window_rect_ = start_window_rect;
    started_zoomed_or_snapped_ = started_zoomed_or_snapped;
    edge_snap_hover_ = EdgeSnapHover::None;
    drag_cancelled_ = false;
    non_movesize_ticks_ = 0;
    stage_ = Stage::Hidden;
    hovered_group_ = -1;
    hovered_zone_ = -1;

    poll_timer_id_ = ::SetTimer(
        nullptr,
        0,
        kDragPollIntervalMs,
        &SnapLayoutOverlay::DragPollTimerProc);
}

std::optional<SnapZoneSelection> SnapLayoutOverlay::EndWindowDrag(
    HWND dragged_hwnd,
    bool cancelled) noexcept {
    std::optional<SnapZoneSelection> selected;

    if (!cancelled && !drag_cancelled_ &&
        drag_hwnd_ != nullptr &&
        (dragged_hwnd == nullptr || dragged_hwnd == drag_hwnd_) &&
        stage_ != Stage::Hidden &&
        !os::uiaccess::IsAsyncKeyDownWithFallback(VK_ESCAPE)) {
        POINT drop_pt{};
        if (::GetCursorPos(&drop_pt) != FALSE) {
            const PointI pt{drop_pt.x, drop_pt.y};
            bool move_reverted_by_cancel = false;
            if (!started_zoomed_or_snapped_ && !drag_start_window_rect_.IsEmpty() &&
                ::IsWindow(drag_hwnd_) != FALSE) {
                const int64_t cdx = static_cast<int64_t>(pt.x) - drag_start_cursor_pt_.x;
                const int64_t cdy = static_cast<int64_t>(pt.y) - drag_start_cursor_pt_.y;
                if ((cdx * cdx + cdy * cdy) >= 256) {
                    RECT cur_rc{};
                    if (::GetWindowRect(drag_hwnd_, &cur_rc) != FALSE) {
                        if (std::abs(cur_rc.left - drag_start_window_rect_.left) <= 2 &&
                            std::abs(cur_rc.top - drag_start_window_rect_.top) <= 2) {
                            move_reverted_by_cancel = true;
                        }
                    }
                }
            }

            if (move_reverted_by_cancel) {
                hovered_group_ = -1;
                hovered_zone_ = -1;
                edge_snap_hover_ = EdgeSnapHover::None;
            } else {
                const MonitorContext drop_mon = ResolveMonitorAtPoint(pt);
                if (stage_ == Stage::Expanded && drop_mon.monitor == active_mon_.monitor) {
                    UpdateHoveredZone(pt, active_mon_);
                } else {
                    hovered_group_ = -1;
                    hovered_zone_ = -1;
                }

                edge_snap_hover_ = EdgeSnapHover::None;
                if (hovered_group_ < 0 || hovered_zone_ < 0) {
                    const EdgeSnapHover drop_edge = DetectEdgeSnapHover(pt, drop_mon, false);
                    if (drop_edge == EdgeSnapHover::LeftHalf) {
                        selected = SnapZoneSelection{
                            drop_mon.monitor,
                            drop_mon.work_area,
                            RectF{0.0f, 0.0f, 0.5f, 1.0f},
                            SnapEdgeKind::LeftHalf,
                        };
                    } else if (drop_edge == EdgeSnapHover::RightHalf) {
                        selected = SnapZoneSelection{
                            drop_mon.monitor,
                            drop_mon.work_area,
                            RectF{0.5f, 0.0f, 1.0f, 1.0f},
                            SnapEdgeKind::RightHalf,
                        };
                    }
                }
            }
        }

        if (!selected.has_value() &&
            hovered_group_ >= 0 &&
            hovered_zone_ >= 0 &&
            !active_mon_.work_area.IsEmpty()) {
            const auto& presets = GetPresets(active_mon_.is_portrait);
            const auto g_idx = static_cast<size_t>(hovered_group_);
            if (g_idx < presets.size() &&
                static_cast<uint8_t>(hovered_zone_) < presets[g_idx].zone_count) {
                selected = SnapZoneSelection{
                    active_mon_.monitor,
                    active_mon_.work_area,
                    presets[g_idx].zones[static_cast<size_t>(hovered_zone_)],
                    SnapEdgeKind::None,
                };
            }
        } else if (!selected.has_value() && !active_mon_.work_area.IsEmpty()) {
            if (edge_snap_hover_ == EdgeSnapHover::LeftHalf) {
                selected = SnapZoneSelection{
                    active_mon_.monitor,
                    active_mon_.work_area,
                    RectF{0.0f, 0.0f, 0.5f, 1.0f},
                    SnapEdgeKind::LeftHalf,
                };
            } else if (edge_snap_hover_ == EdgeSnapHover::RightHalf) {
                selected = SnapZoneSelection{
                    active_mon_.monitor,
                    active_mon_.work_area,
                    RectF{0.5f, 0.0f, 1.0f, 1.0f},
                    SnapEdgeKind::RightHalf,
                };
            }
        }
    }

    TeardownSessionAndReleaseGpu();
    return selected;
}

void SnapLayoutOverlay::BeginCustomDrag(PointI start_cursor_pt) noexcept {
    TeardownSessionAndReleaseGpu();
    if (render_engine_ == nullptr) {
        return;
    }

    custom_drag_active_ = true;
    edge_snap_hover_ = EdgeSnapHover::None;
    drag_start_cursor_pt_ = start_cursor_pt;
    drag_cancelled_ = false;
    stage_ = Stage::Hidden;
    hovered_group_ = -1;
    hovered_zone_ = -1;
    UpdateCustomDrag(start_cursor_pt, false);
}

void SnapLayoutOverlay::UpdateCustomDrag(
    PointI cursor_screen_px,
    bool suppress_snap) noexcept {
    if (!custom_drag_active_) {
        return;
    }
    if (os::uiaccess::IsAsyncKeyDownWithFallback(VK_ESCAPE)) {
        CancelActiveDrag();
        return;
    }

    if (suppress_snap) {
        edge_snap_hover_ = EdgeSnapHover::None;
        hovered_group_ = -1;
        hovered_zone_ = -1;
        HideZonePreview();
        if (stage_ != Stage::Hidden) {
            TransitionToStage(Stage::Hidden, active_mon_);
        }
        return;
    }

    const MonitorContext mon_ctx = ResolveMonitorAtPoint(cursor_screen_px);
    if (mon_ctx.monitor == nullptr || mon_ctx.work_area.IsEmpty()) {
        return;
    }

    if (stage_ == Stage::Hidden ||
        mon_ctx.monitor != active_mon_.monitor ||
        mon_ctx.work_area != active_mon_.work_area) {
        HideZonePreview();
        hovered_group_ = -1;
        hovered_zone_ = -1;
        edge_snap_hover_ = EdgeSnapHover::None;
        TransitionToStage(
            ComputePillExpandTriggerRectPx(mon_ctx).Contains(cursor_screen_px)
                ? Stage::Expanded
                : Stage::PillHint,
            mon_ctx);
        if (stage_ == Stage::Expanded) {
            UpdateHoveredZone(cursor_screen_px, active_mon_);
        }
    } else if (stage_ == Stage::PillHint) {
        if (ComputePillExpandTriggerRectPx(active_mon_).Contains(cursor_screen_px)) {
            if (edge_snap_hover_ != EdgeSnapHover::None) {
                edge_snap_hover_ = EdgeSnapHover::None;
                HideZonePreview();
            }
            TransitionToStage(Stage::Expanded, active_mon_);
            UpdateHoveredZone(cursor_screen_px, active_mon_);
        }
    } else if (stage_ == Stage::Expanded) {
        if (!ComputeExpandedKeepOpenRectPx(active_mon_).Contains(cursor_screen_px)) {
            HideZonePreview();
            hovered_group_ = -1;
            hovered_zone_ = -1;
            edge_snap_hover_ = EdgeSnapHover::None;
            TransitionToStage(Stage::PillHint, active_mon_);
        } else {
            UpdateHoveredZone(cursor_screen_px, active_mon_);
        }
    }

    UpdateEdgeSnapPreview(cursor_screen_px, true);
}

events::CustomDragSnapOutcome SnapLayoutOverlay::EndCustomDrag(
    PointI cursor_screen_px,
    bool cancelled) noexcept {
    events::CustomDragSnapOutcome outcome{};
    if (!cancelled && !drag_cancelled_ && custom_drag_active_ &&
        !os::uiaccess::IsAsyncKeyDownWithFallback(VK_ESCAPE)) {
        if (stage_ != Stage::Hidden) {
            UpdateCustomDrag(cursor_screen_px, false);
        }
        if (stage_ == Stage::Expanded &&
            hovered_group_ >= 0 &&
            hovered_zone_ >= 0 &&
            !active_mon_.work_area.IsEmpty()) {
            const auto& presets = GetPresets(active_mon_.is_portrait);
            const auto g_idx = static_cast<size_t>(hovered_group_);
            if (g_idx < presets.size() &&
                static_cast<uint8_t>(hovered_zone_) < presets[g_idx].zone_count) {
                outcome.action = events::CustomDragSnapAction::SnapToZone;
                outcome.monitor = active_mon_.monitor;
                outcome.workAreaRect = active_mon_.work_area;
                outcome.zoneRatio = presets[g_idx].zones[static_cast<size_t>(hovered_zone_)];
                outcome.isEdgeHalfSnap = false;
            }
        } else if (edge_snap_hover_ == EdgeSnapHover::LeftHalf && !active_mon_.work_area.IsEmpty()) {
            outcome.action = events::CustomDragSnapAction::SnapToZone;
            outcome.monitor = active_mon_.monitor;
            outcome.workAreaRect = active_mon_.work_area;
            outcome.zoneRatio = RectF{0.0f, 0.0f, 0.5f, 1.0f};
            outcome.isEdgeHalfSnap = true;
        } else if (edge_snap_hover_ == EdgeSnapHover::RightHalf && !active_mon_.work_area.IsEmpty()) {
            outcome.action = events::CustomDragSnapAction::SnapToZone;
            outcome.monitor = active_mon_.monitor;
            outcome.workAreaRect = active_mon_.work_area;
            outcome.zoneRatio = RectF{0.5f, 0.0f, 1.0f, 1.0f};
            outcome.isEdgeHalfSnap = true;
        } else if (edge_snap_hover_ == EdgeSnapHover::TopMaximize && !active_mon_.work_area.IsEmpty()) {
            outcome.action = events::CustomDragSnapAction::MaximizeOnMonitor;
            outcome.monitor = active_mon_.monitor;
            outcome.workAreaRect = active_mon_.work_area;
            outcome.zoneRatio = RectF{0.0f, 0.0f, 1.0f, 1.0f};
        }
    }

    TeardownSessionAndReleaseGpu();
    return outcome;
}

void SnapLayoutOverlay::CancelActiveDrag() noexcept {
    drag_cancelled_ = true;
    TeardownSessionAndReleaseGpu();
}

void CALLBACK SnapLayoutOverlay::DragPollTimerProc(
    HWND /*hwnd*/,
    UINT /*msg*/,
    UINT_PTR /*id_event*/,
    DWORD /*time_ms*/) noexcept {
    if (g_active_overlay != nullptr) {
        g_active_overlay->OnDragPollTick();
    }
}

void SnapLayoutOverlay::OnDragPollTick() noexcept {
    if (drag_hwnd_ == nullptr || !::IsWindow(drag_hwnd_) || !::IsWindowVisible(drag_hwnd_)) {
        CancelActiveDrag();
        return;
    }

    if (os::uiaccess::IsAsyncKeyDownWithFallback(VK_ESCAPE)) {
        CancelActiveDrag();
        return;
    }

    if (drag_thread_id_ != 0) {
        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        if (::GetGUIThreadInfo(drag_thread_id_, &gti) != FALSE) {
            if ((gti.flags & GUI_INMOVESIZE) == 0) {
                if (++non_movesize_ticks_ >= 16) {
                    TeardownSessionAndReleaseGpu();
                    return;
                }
            } else {
                non_movesize_ticks_ = 0;
            }
        }
    }

    if (!started_zoomed_or_snapped_ && !drag_start_window_rect_.IsEmpty()) {
        RECT cur_win_rc{};
        if (::GetWindowRect(drag_hwnd_, &cur_win_rc) != FALSE &&
            ::MonitorFromWindow(drag_hwnd_, MONITOR_DEFAULTTONEAREST) == drag_start_monitor_) {
            const RectI cur = FromWin32Rect(cur_win_rc);
            const int32_t dw = std::abs(cur.Width() - drag_start_window_rect_.Width());
            const int32_t dh = std::abs(cur.Height() - drag_start_window_rect_.Height());
            if (dw > 8 || dh > 8) {
                CancelActiveDrag();
                return;
            }
        }
    }

    POINT raw_pt{};
    if (::GetCursorPos(&raw_pt) == FALSE) {
        return;
    }
    const PointI pt{raw_pt.x, raw_pt.y};
    const MonitorContext mon_ctx = ResolveMonitorAtPoint(pt);
    if (mon_ctx.monitor == nullptr || mon_ctx.work_area.IsEmpty()) {
        return;
    }

    if (stage_ == Stage::Hidden) {
        const int32_t min_delta_px = (std::max)(4, DipToPhysical(kDragActivationThresholdDip, mon_ctx.dpi));
        const int64_t dx = static_cast<int64_t>(pt.x) - drag_start_cursor_pt_.x;
        const int64_t dy = static_cast<int64_t>(pt.y) - drag_start_cursor_pt_.y;
        if ((dx * dx + dy * dy) < static_cast<int64_t>(min_delta_px) * min_delta_px) {
            return;
        }

        if (ComputePillExpandTriggerRectPx(mon_ctx).Contains(pt)) {
            TransitionToStage(Stage::Expanded, mon_ctx);
            UpdateHoveredZone(pt, active_mon_);
        } else {
            TransitionToStage(Stage::PillHint, mon_ctx);
        }
        UpdateEdgeSnapPreview(pt, false);
        return;
    }

    if (mon_ctx.monitor != active_mon_.monitor || mon_ctx.work_area != active_mon_.work_area) {
        HideZonePreview();
        hovered_group_ = -1;
        hovered_zone_ = -1;
        edge_snap_hover_ = EdgeSnapHover::None;
        TransitionToStage(
            ComputePillExpandTriggerRectPx(mon_ctx).Contains(pt) ? Stage::Expanded : Stage::PillHint,
            mon_ctx);
        if (stage_ == Stage::Expanded) {
            UpdateHoveredZone(pt, active_mon_);
        }
        UpdateEdgeSnapPreview(pt, false);
        return;
    }

    if (stage_ == Stage::PillHint) {
        if (ComputePillExpandTriggerRectPx(active_mon_).Contains(pt)) {
            if (edge_snap_hover_ != EdgeSnapHover::None) {
                edge_snap_hover_ = EdgeSnapHover::None;
                HideZonePreview();
            }
            TransitionToStage(Stage::Expanded, active_mon_);
            UpdateHoveredZone(pt, active_mon_);
        }
        UpdateEdgeSnapPreview(pt, false);
        return;
    }

    if (stage_ == Stage::Expanded) {
        if (!ComputeExpandedKeepOpenRectPx(active_mon_).Contains(pt)) {
            HideZonePreview();
            hovered_group_ = -1;
            hovered_zone_ = -1;
            edge_snap_hover_ = EdgeSnapHover::None;
            TransitionToStage(Stage::PillHint, active_mon_);
            UpdateEdgeSnapPreview(pt, false);
            return;
        }
        UpdateHoveredZone(pt, active_mon_);
        UpdateEdgeSnapPreview(pt, false);
    }
}

void SnapLayoutOverlay::TransitionToStage(Stage next_stage, const MonitorContext& mon_ctx) {
    if (next_stage == Stage::Hidden) {
        HideZonePreview();
        if (pill_window_.IsValid() && pill_window_.IsVisible()) {
            pill_window_.Hide();
        }
        if (IsValid() && IsVisible()) {
            Hide();
        }
        stage_ = Stage::Hidden;
        return;
    }

    const RectI target_bounds = ComputeStageBoundsPx(next_stage, mon_ctx);
    if (target_bounds.IsEmpty()) {
        return;
    }

    const Stage prev_stage = stage_;
    stage_ = Stage::Hidden;

    if (next_stage == Stage::PillHint) {
        if (IsValid() && IsVisible()) {
            Hide();
        }
        if (surface_.IsValid() && !surface_.IsSuspended()) {
            surface_.SuspendSurfaceResources();
        }
        if (!EnsurePillWindowAndSurface(target_bounds, mon_ctx.dpi)) {
            stage_ = prev_stage;
            return;
        }

        active_mon_ = mon_ctx;
        stage_ = Stage::PillHint;
        overlay_bounds_px_ = target_bounds;

        RenderPillOverlay();
        if (!pill_window_.IsVisible()) {
            pill_window_.Show(SW_SHOWNOACTIVATE);
        }
        pill_window_.SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        return;
    }

    if (pill_window_.IsValid() && pill_window_.IsVisible()) {
        pill_window_.Hide();
    }
    if (pill_surface_.IsValid() && !pill_surface_.IsSuspended()) {
        pill_surface_.SuspendSurfaceResources();
    }
    if (!EnsureOverlayWindowAndSurface(target_bounds, mon_ctx.dpi)) {
        stage_ = prev_stage;
        return;
    }

    active_mon_ = mon_ctx;
    stage_ = next_stage;
    overlay_bounds_px_ = target_bounds;

    RenderOverlay();
    if (!IsVisible()) {
        Show(SW_SHOWNOACTIVATE);
    }
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

bool SnapLayoutOverlay::EnsurePillWindowAndSurface(const RectI& bounds_px, uint32_t dpi) {
    if (!pill_window_.IsValid()) {
        pill_window_.SetMessageCallback(
            [this](HWND hwnd, UINT msg, WPARAM /*wparam*/, LPARAM /*lparam*/) -> std::optional<LRESULT> {
                switch (msg) {
                    case WM_MOUSEACTIVATE:
                        return MA_NOACTIVATE;
                    case WM_NCHITTEST:
                        return HTTRANSPARENT;
                    case WM_PAINT: {
                        PAINTSTRUCT ps{};
                        ::BeginPaint(hwnd, &ps);
                        if (stage_ == Stage::PillHint && pill_surface_.IsValid() && !pill_surface_.IsSuspended()) {
                            RenderPillOverlay();
                        }
                        ::EndPaint(hwnd, &ps);
                        return 0;
                    }
                    case WM_DPICHANGED:
                        // Pill bounds & DPI are always computed explicitly from target monitor.
                        return 0;
                    default:
                        return std::nullopt;
                }
            });

        os::WindowCreateParams params{};
        params.class_name = kSnapOverlayWindowClass;
        params.window_name = L"LiteShell Snap Layouts";
        params.style = WS_POPUP;
        params.ex_style =
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP;
        params.bounds = bounds_px;
        if (!pill_window_.Create(params)) {
            return false;
        }

        const DWMNCRENDERINGPOLICY ncrp = DWMNCRP_DISABLED;
        (void)::DwmSetWindowAttribute(
            pill_window_.GetHwnd(), DWMWA_NCRENDERING_POLICY, &ncrp, sizeof(ncrp));
        (void)pill_window_.SetCornerPreference(os::WindowCornerMode::DoNotRound);
    } else if (pill_window_.GetWindowBounds() != bounds_px) {
        pill_window_.SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }

    if (!pill_surface_.IsValid()) {
        if (!pill_surface_.Initialize(
                render_engine_,
                pill_window_.GetHwnd(),
                bounds_px.Width(),
                bounds_px.Height(),
                dpi)) {
            return false;
        }
    } else if (pill_surface_.IsSuspended() ||
               pill_surface_.GetSizePx() != bounds_px.Size() ||
               pill_surface_.GetDpi() != dpi) {
        if (!pill_surface_.Resize(bounds_px.Width(), bounds_px.Height(), dpi)) {
            return false;
        }
    }

    pill_surface_.Invalidate();
    return true;
}

void SnapLayoutOverlay::RenderPillOverlay() {
    if (!pill_window_.IsValid() || !pill_surface_.IsValid() || brush_cache_ == nullptr ||
        stage_ != Stage::PillHint) {
        return;
    }

    if (!pill_surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
        return;
    }

    ID2D1DeviceContext* dc = pill_surface_.GetDeviceContext();
    const SizeF size_dip = pill_surface_.GetSizeDip();

    bool is_dark_mode = true;
    bool transparency_enabled = true;
    ColorRgba bg_col = ColorRgba{0.135f, 0.140f, 0.160f, 0.62f};
    if (theme_manager_ != nullptr) {
        const auto theme = theme_manager_->GetResolvedTheme();
        is_dark_mode = theme.is_dark_mode;
        transparency_enabled = theme.system_transparency_enabled;
        if (!transparency_enabled) {
            bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
                theme,
                core::ShellSurfaceKind::Flyout,
                false,
                false);
        } else {
            bg_col = is_dark_mode
                ? ColorRgba{0.135f, 0.140f, 0.160f, 0.62f}
                : ColorRgba{0.955f, 0.960f, 0.975f, 0.58f};
        }
    }

    // Inset by 0.5 DIP so hardware-antialiased full-capsule ends are never clipped at swapchain edges
    const float inset = 0.5f;
    const float right = (std::max)(inset + 1.0f, size_dip.width - inset);
    const float bottom = (std::max)(inset + 1.0f, size_dip.height - inset);
    const float capsule_r = (bottom - inset) * 0.5f;
    const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
        D2D1::RectF(inset, inset, right, bottom),
        capsule_r,
        capsule_r);

    if (auto* bg_brush = brush_cache_->GetOrCreateSolidBrush(bg_col)) {
        dc->FillRoundedRectangle(pill_rr, bg_brush);
    }

    const ColorRgba border_col = transparency_enabled
        ? (is_dark_mode ? ColorRgba{1.0f, 1.0f, 1.0f, 0.18f} : ColorRgba{0.0f, 0.0f, 0.0f, 0.13f})
        : brush_cache_->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
    if (auto* border_brush = brush_cache_->GetOrCreateSolidBrush(border_col)) {
        dc->DrawRoundedRectangle(pill_rr, border_brush, 1.0f);
    }

    // Centered 44x4 DIP capsule indicator
    const float ix = (size_dip.width - kPillIndicatorWidthDip) * 0.5f;
    const float iy = (size_dip.height - kPillIndicatorHeightDip) * 0.5f;
    ColorRgba ind_col = is_dark_mode
        ? ColorRgba{0.92f, 0.94f, 0.98f, 0.68f}
        : ColorRgba{0.25f, 0.27f, 0.31f, 0.65f};
    if (auto* ind_brush = brush_cache_->GetOrCreateSolidBrush(ind_col)) {
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(ix, iy, ix + kPillIndicatorWidthDip, iy + kPillIndicatorHeightDip),
                kPillIndicatorHeightDip * 0.5f,
                kPillIndicatorHeightDip * 0.5f),
            ind_brush);
    }

    (void)pill_surface_.EndDrawAndPresent(false);
}

bool SnapLayoutOverlay::EnsureOverlayWindowAndSurface(const RectI& bounds_px, uint32_t dpi) {
    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kSnapOverlayWindowClass;
        params.window_name = L"LiteShell Snap Layouts";
        params.style = WS_POPUP;
        params.ex_style =
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST;
        params.bounds = bounds_px;
        if (!Create(params)) {
            return false;
        }
        material_applied_ = false;
    } else if (GetWindowBounds() != bounds_px) {
        SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }

    if (!material_applied_) {
        if (theme_manager_ != nullptr) {
            backdrop_active_ = theme_manager_->ApplyWindowMaterial(
                GetHwnd(),
                core::ShellSurfaceKind::Flyout,
                true);
        } else {
            (void)SetCornerPreference(os::WindowCornerMode::Round);
        }
        material_applied_ = true;
    }

    if (!surface_.IsValid()) {
        if (!surface_.Initialize(
                render_engine_,
                GetHwnd(),
                bounds_px.Width(),
                bounds_px.Height(),
                dpi)) {
            return false;
        }
    } else if (surface_.IsSuspended() ||
               surface_.GetSizePx() != bounds_px.Size() ||
               surface_.GetDpi() != dpi) {
        if (!surface_.Resize(bounds_px.Width(), bounds_px.Height(), dpi)) {
            return false;
        }
    }

    surface_.Invalidate();
    return true;
}

void SnapLayoutOverlay::RenderOverlay() {
    if (!IsValid() || !surface_.IsValid() || brush_cache_ == nullptr || stage_ != Stage::Expanded) {
        return;
    }

    if (!surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
        return;
    }

    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    const SizeF size_dip = surface_.GetSizeDip();

    bool is_dark_mode = true;
    float panel_radius = 8.0f;
    ColorRgba bg_col = brush_cache_->GetBrushColor(core::ThemeBrushRole::BgElevated);
    if (theme_manager_ != nullptr) {
        const auto theme = theme_manager_->GetResolvedTheme();
        is_dark_mode = theme.is_dark_mode;
        panel_radius = std::clamp(theme.corner_radius_dip, 6.0f, 12.0f);
        bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
            theme,
            core::ShellSurfaceKind::Flyout,
            backdrop_active_,
            /*elevated_flyout=*/false);
    }

    // Outer Shell frosted-glass surface & 1px subtle border (unified Shell glass tint)
    const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
        D2D1::RectF(0.0f, 0.0f, size_dip.width, size_dip.height),
        panel_radius,
        panel_radius);
    if (auto* bg_brush = brush_cache_->GetOrCreateSolidBrush(bg_col)) {
        dc->FillRoundedRectangle(outer_rr, bg_brush);
    }

    const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
        D2D1::RectF(0.5f, 0.5f, (std::max)(1.0f, size_dip.width - 0.5f), (std::max)(1.0f, size_dip.height - 0.5f)),
        (std::max)(0.0f, panel_radius - 0.5f),
        (std::max)(0.0f, panel_radius - 0.5f));
    if (auto* border_brush = brush_cache_->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
        dc->DrawRoundedRectangle(border_rr, border_brush, 1.0f);
    }

    {
        const auto& presets = GetPresets(active_mon_.is_portrait);

        // Quiet recessed screen container + flat borderless tonal zone blocks:
        // Avoids per-group DrawRoundedRectangle stroke tessellation which overflows Direct2D's
        // geometry batch buffer on Qualcomm Adreno UMA GPUs and pins ~65 MB of 8 MB VidMm slabs.
        const ColorRgba well_bg_rest = is_dark_mode
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.045f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.035f};
        const ColorRgba zone_fill_rest = is_dark_mode
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.13f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.095f};
        const ColorRgba zone_fill_group_active = is_dark_mode
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.17f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.125f};

        ID2D1SolidColorBrush* br_well_rest = brush_cache_->GetOrCreateSolidBrush(well_bg_rest);
        ID2D1SolidColorBrush* br_well_hover = brush_cache_->GetBrush(core::ThemeBrushRole::HoverOverlay);
        ID2D1SolidColorBrush* br_zone_rest = brush_cache_->GetOrCreateSolidBrush(zone_fill_rest);
        ID2D1SolidColorBrush* br_zone_group = brush_cache_->GetOrCreateSolidBrush(zone_fill_group_active);
        ID2D1SolidColorBrush* br_zone_accent = brush_cache_->GetBrush(core::ThemeBrushRole::Accent);

        const ExpandedBarLayout bar_layout =
            ComputeExpandedBarLayoutDip(active_mon_.is_portrait, size_dip.width);

        dc->PushAxisAlignedClip(
            D2D1::RectF(0.0f, 0.0f, size_dip.width, size_dip.height),
            D2D1_ANTIALIAS_MODE_ALIASED);

        for (size_t g = 0; g < presets.size(); ++g) {
            const RectF group_rc = ComputeGroupFrameRectDip(g, bar_layout);
            const bool group_hovered = (static_cast<int32_t>(g) == hovered_group_);

            const D2D1_ROUNDED_RECT group_fill_rr = D2D1::RoundedRect(
                D2D1::RectF(group_rc.left, group_rc.top, group_rc.right, group_rc.bottom),
                bar_layout.group_corner_radius,
                bar_layout.group_corner_radius);
            if (ID2D1SolidColorBrush* well_br = group_hovered ? br_well_hover : br_well_rest) {
                dc->FillRoundedRectangle(group_fill_rr, well_br);
            }

            const auto& preset = presets[g];
            for (uint8_t z = 0; z < preset.zone_count; ++z) {
                const RectF tile_rc = ComputeSubZoneTileRectDip(group_rc, preset.zones[z], bar_layout);
                const bool zone_hovered =
                    group_hovered && (static_cast<int32_t>(z) == hovered_zone_);

                ID2D1SolidColorBrush* tile_br = zone_hovered
                    ? br_zone_accent
                    : (group_hovered ? br_zone_group : br_zone_rest);
                if (tile_br != nullptr) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(tile_rc.left, tile_rc.top, tile_rc.right, tile_rc.bottom),
                            bar_layout.zone_corner_radius,
                            bar_layout.zone_corner_radius),
                        tile_br);
                }
            }
        }

        dc->PopAxisAlignedClip();
    }

    (void)surface_.EndDrawAndPresent(false);
}

SnapLayoutOverlay::MonitorContext SnapLayoutOverlay::ResolveMonitorAtPoint(PointI pt) const noexcept {
    MonitorContext ctx{};
    if (work_area_mgr_ != nullptr) {
        if (const os::MonitorInfo* info = work_area_mgr_->FindMonitorFromPoint(pt)) {
            ctx.monitor = info->handle;
            ctx.work_area = info->work_area_rect;
            ctx.dpi = (info->dpi > 0) ? info->dpi : kDefaultSystemDpi;
            ctx.is_portrait = info->work_area_rect.Height() > info->work_area_rect.Width();
            return ctx;
        }
    }

    const POINT win_pt{pt.x, pt.y};
    HMONITOR hmon = ::MonitorFromPoint(win_pt, MONITOR_DEFAULTTONEAREST);
    if (hmon != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(hmon, &mi) != FALSE) {
            ctx.monitor = hmon;
            ctx.work_area = FromWin32Rect(mi.rcWork);
            ctx.dpi = GetDpiForMonitorSafe(hmon);
            ctx.is_portrait = ctx.work_area.Height() > ctx.work_area.Width();
        }
    }
    return ctx;
}

RectI SnapLayoutOverlay::ComputeStageBoundsPx(
    Stage stage,
    const MonitorContext& mon_ctx) const noexcept {
    if (mon_ctx.work_area.IsEmpty()) {
        return {};
    }

    const uint32_t dpi = mon_ctx.dpi;
    if (stage == Stage::PillHint) {
        const int32_t w = (std::max)(48, DipToPhysical(kPillWidthDip, dpi));
        const int32_t h = (std::max)(16, DipToPhysical(kPillHeightDip, dpi));
        const int32_t x = mon_ctx.work_area.left + (mon_ctx.work_area.Width() - w) / 2;
        const int32_t y = mon_ctx.work_area.top + DipToPhysical(kPillTopOffsetDip, dpi);
        return RectI::FromXYWH(x, y, w, h);
    }

    if (stage == Stage::Expanded) {
        const int32_t max_w_px = (std::min)(
            mon_ctx.work_area.Width(),
            (std::max)(160, mon_ctx.work_area.Width() - DipToPhysical(24.0f, dpi)));
        const float max_w_dip = PhysicalToDip(max_w_px, dpi);
        const ExpandedBarLayout bar_layout =
            ComputeExpandedBarLayoutDip(mon_ctx.is_portrait, max_w_dip);
        const int32_t w = (std::min)(
            max_w_px,
            (std::max)(1, DipToPhysical(bar_layout.bar_size.width, dpi)));
        const int32_t h = (std::max)(36, DipToPhysical(bar_layout.bar_size.height, dpi));
        const int32_t x = std::clamp(
            mon_ctx.work_area.left + (mon_ctx.work_area.Width() - w) / 2,
            mon_ctx.work_area.left,
            (std::max)(mon_ctx.work_area.left, mon_ctx.work_area.right - w));
        const int32_t y = mon_ctx.work_area.top + DipToPhysical(kBarTopOffsetDip, dpi);
        return RectI::FromXYWH(x, y, w, h);
    }

    return {};
}

RectI SnapLayoutOverlay::ComputePillExpandTriggerRectPx(
    const MonitorContext& mon_ctx) const noexcept {
    const int32_t cx = mon_ctx.work_area.Center().x;
    const int32_t half_w = DipToPhysical(kPillExpandHalfWidthDip, mon_ctx.dpi);
    const int32_t top = mon_ctx.work_area.top - DipToPhysical(6.0f, mon_ctx.dpi);
    const int32_t bottom = mon_ctx.work_area.top + DipToPhysical(kPillExpandBottomDip, mon_ctx.dpi);
    return RectI{cx - half_w, top, cx + half_w, bottom};
}

RectI SnapLayoutOverlay::ComputeExpandedKeepOpenRectPx(
    const MonitorContext& mon_ctx) const noexcept {
    const RectI bar_px = ComputeStageBoundsPx(Stage::Expanded, mon_ctx);
    const int32_t margin = DipToPhysical(kKeepOpenMarginDip, mon_ctx.dpi);
    return RectI{
        bar_px.left - margin,
        mon_ctx.work_area.top - DipToPhysical(8.0f, mon_ctx.dpi),
        bar_px.right + margin,
        bar_px.bottom + margin,
    };
}

void SnapLayoutOverlay::UpdateHoveredZone(PointI screen_pt, const MonitorContext& mon_ctx) {
    int32_t next_group = -1;
    int32_t next_zone = -1;

    if (!overlay_bounds_px_.IsEmpty()) {
        const float local_x = PhysicalToDip(screen_pt.x - overlay_bounds_px_.left, mon_ctx.dpi);
        const float local_y = PhysicalToDip(screen_pt.y - overlay_bounds_px_.top, mon_ctx.dpi);
        const float bar_w_dip = PhysicalToDip(overlay_bounds_px_.Width(), mon_ctx.dpi);
        const float bar_h_dip = PhysicalToDip(overlay_bounds_px_.Height(), mon_ctx.dpi);

        if (local_x >= 0.0f && local_x < bar_w_dip &&
            local_y >= 0.0f && local_y < bar_h_dip) {
            const auto& presets = GetPresets(mon_ctx.is_portrait);
            const ExpandedBarLayout bar_layout =
                ComputeExpandedBarLayoutDip(mon_ctx.is_portrait, bar_w_dip);
            const float zone_slop = 1.5f * bar_layout.scale;

            for (size_t g = 0; g < presets.size(); ++g) {
                const RectF group_rc = ComputeGroupFrameRectDip(g, bar_layout);
                if (local_x < group_rc.left || local_x >= group_rc.right ||
                    local_y < group_rc.top || local_y >= group_rc.bottom) {
                    continue;
                }
                next_group = static_cast<int32_t>(g);
                const auto& preset = presets[g];
                for (uint8_t z = 0; z < preset.zone_count; ++z) {
                    const RectF tile_rc = ComputeSubZoneTileRectDip(group_rc, preset.zones[z], bar_layout);
                    if (local_x >= tile_rc.left - zone_slop && local_x < tile_rc.right + zone_slop &&
                        local_y >= tile_rc.top - zone_slop && local_y < tile_rc.bottom + zone_slop) {
                        next_zone = static_cast<int32_t>(z);
                        break;
                    }
                }
                break;
            }
        }
    }

    if (next_group != hovered_group_ || next_zone != hovered_zone_) {
        hovered_group_ = next_group;
        hovered_zone_ = next_zone;
        surface_.Invalidate();
        RenderOverlay();

        if (hovered_group_ >= 0 && hovered_zone_ >= 0) {
            const auto& presets = GetPresets(mon_ctx.is_portrait);
            const RectF& ratio =
                presets[static_cast<size_t>(hovered_group_)].zones[static_cast<size_t>(hovered_zone_)];
            ShowOrUpdateZonePreview(mon_ctx, ratio);
        } else {
            HideZonePreview();
        }
    }
}

SnapLayoutOverlay::EdgeSnapHover SnapLayoutOverlay::DetectEdgeSnapHover(
    PointI screen_pt,
    const MonitorContext& mon_ctx,
    bool allow_top_maximize) const noexcept {
    if (mon_ctx.work_area.IsEmpty()) {
        return EdgeSnapHover::None;
    }

    const int32_t top_max_band_px = (std::max)(2, DipToPhysical(kTopMaximizeBandDip, mon_ctx.dpi));
    const int32_t top_slop_px = DipToPhysical(kTopMaximizeSlopDip, mon_ctx.dpi);
    if (allow_top_maximize &&
        screen_pt.x >= mon_ctx.work_area.left &&
        screen_pt.x < mon_ctx.work_area.right &&
        screen_pt.y >= mon_ctx.work_area.top - top_slop_px &&
        screen_pt.y <= mon_ctx.work_area.top + top_max_band_px) {
        return EdgeSnapHover::TopMaximize;
    }

    const int32_t side_band_px = (std::max)(4, DipToPhysical(kSideEdgeSnapBandDip, mon_ctx.dpi));
    const int32_t side_slop_px = DipToPhysical(kSideEdgeSnapSlopDip, mon_ctx.dpi);
    if (screen_pt.y > mon_ctx.work_area.top + top_max_band_px &&
        screen_pt.y < mon_ctx.work_area.bottom) {
        if (screen_pt.x >= mon_ctx.work_area.left - side_slop_px &&
            screen_pt.x <= mon_ctx.work_area.left + side_band_px) {
            return EdgeSnapHover::LeftHalf;
        }
        if (screen_pt.x >= mon_ctx.work_area.right - 1 - side_band_px &&
            screen_pt.x <= mon_ctx.work_area.right - 1 + side_slop_px) {
            return EdgeSnapHover::RightHalf;
        }
    }

    return EdgeSnapHover::None;
}

void SnapLayoutOverlay::UpdateEdgeSnapPreview(
    PointI screen_pt,
    bool allow_top_maximize) noexcept {
    if (hovered_zone_ >= 0) {
        edge_snap_hover_ = EdgeSnapHover::None;
        return;
    }

    const EdgeSnapHover next_edge = DetectEdgeSnapHover(screen_pt, active_mon_, allow_top_maximize);
    if (next_edge == EdgeSnapHover::TopMaximize) {
        edge_snap_hover_ = next_edge;
        ShowOrUpdateZonePreview(active_mon_, RectF{0.0f, 0.0f, 1.0f, 1.0f});
    } else if (next_edge == EdgeSnapHover::LeftHalf) {
        edge_snap_hover_ = next_edge;
        ShowOrUpdateZonePreview(active_mon_, RectF{0.0f, 0.0f, 0.5f, 1.0f});
    } else if (next_edge == EdgeSnapHover::RightHalf) {
        edge_snap_hover_ = next_edge;
        ShowOrUpdateZonePreview(active_mon_, RectF{0.5f, 0.0f, 1.0f, 1.0f});
    } else if (edge_snap_hover_ != EdgeSnapHover::None) {
        edge_snap_hover_ = EdgeSnapHover::None;
        HideZonePreview();
    }
}

bool SnapLayoutOverlay::EnsurePreviewWindow() noexcept {
    if (preview_hwnd_ != nullptr && ::IsWindow(preview_hwnd_) != FALSE) {
        return true;
    }

    HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    if (!::GetClassInfoExW(hinst, kSnapPreviewWindowClass, &wc)) {
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &SnapLayoutOverlay::PreviewWndProc;
        wc.hInstance = hinst;
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSnapPreviewWindowClass;
        if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    }

    preview_hwnd_ = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST,
        kSnapPreviewWindowClass,
        L"",
        WS_POPUP,
        0,
        0,
        1,
        1,
        nullptr,
        nullptr,
        hinst,
        this);

    if (preview_hwnd_ == nullptr) {
        return false;
    }

    preview_material_applied_ = false;
    return true;
}

void SnapLayoutOverlay::ApplyPreviewGlassMaterial(
    bool is_dark,
    bool& out_translucent_backdrop) noexcept {
    out_translucent_backdrop = false;
    if (preview_hwnd_ == nullptr) {
        return;
    }

    (void)SetWindowDarkMode(preview_hwnd_, is_dark);
    (void)SetWindowCornerPreference(preview_hwnd_, os::WindowCornerMode::Round);

    bool sys_transparency = true;
    os::WindowBackdropMode mode = os::WindowBackdropMode::Blur;
    const ColorRgba tint = is_dark
        ? ColorRgba{0.12f, 0.13f, 0.16f, 0.18f}
        : ColorRgba{0.95f, 0.96f, 0.99f, 0.22f};

    if (theme_manager_ != nullptr) {
        const auto theme = theme_manager_->GetResolvedTheme();
        sys_transparency = theme.system_transparency_enabled;
        if (theme.material_style == core::ShellMaterialStyle::Win11) {
            mode = os::WindowBackdropMode::Acrylic;
        }
    }

    if (sys_transparency) {
        out_translucent_backdrop = ApplyWindowBackdrop(preview_hwnd_, mode, tint);
    }

    if (!out_translucent_backdrop) {
        const MARGINS full_glass{-1, -1, -1, -1};
        (void)::DwmExtendFrameIntoClientArea(preview_hwnd_, &full_glass);
        HRGN empty_rgn = ::CreateRectRgn(0, 0, -1, -1);
        DWM_BLURBEHIND bb{};
        bb.dwFlags = DWM_BB_ENABLE | DWM_BB_BLURREGION;
        bb.fEnable = TRUE;
        bb.hRgnBlur = empty_rgn;
        bb.fTransitionOnMaximized = FALSE;
        (void)::DwmEnableBlurBehindWindow(preview_hwnd_, &bb);
        if (empty_rgn != nullptr) {
            ::DeleteObject(empty_rgn);
        }
    }

    preview_material_applied_ = true;
    preview_last_dark_ = is_dark;
}

void SnapLayoutOverlay::ShowOrUpdateZonePreview(
    const MonitorContext& mon_ctx,
    const RectF& zone_ratio) noexcept {
    if (!EnsurePreviewWindow()) {
        return;
    }

    const RectI raw_zone_px = ComputeZonePixelRect(mon_ctx.work_area, zone_ratio);
    const int32_t inset_px = DipToPhysical(kZonePreviewInsetDip, mon_ctx.dpi);
    RectI preview_rc = raw_zone_px.Inflate(-inset_px, -inset_px);
    if (preview_rc.IsEmpty()) {
        preview_rc = raw_zone_px;
    }

    bool is_dark = true;
    ColorRgba accent{0.0f, 0.47f, 0.83f, 1.0f};
    if (theme_manager_ != nullptr) {
        const auto theme = theme_manager_->GetResolvedTheme();
        is_dark = theme.is_dark_mode;
        accent = theme.accent_color;
    }

    bool backdrop_ok = true;
    if (!preview_material_applied_ || preview_last_dark_ != is_dark) {
        ApplyPreviewGlassMaterial(is_dark, backdrop_ok);
    } else if (theme_manager_ != nullptr) {
        backdrop_ok = theme_manager_->GetResolvedTheme().system_transparency_enabled;
    }

    const ColorRgba base_glass = is_dark
        ? ColorRgba{0.13f, 0.14f, 0.17f, 1.0f}
        : ColorRgba{0.95f, 0.96f, 0.99f, 1.0f};
    const float wash_alpha = backdrop_ok ? (is_dark ? 0.18f : 0.22f) : (is_dark ? 0.34f : 0.36f);
    const uint32_t next_premul = PackPremultipliedBgra(
        BlendRgb(base_glass, accent, is_dark ? 0.22f : 0.18f, wash_alpha));

    const bool color_changed = (next_premul != preview_premul_bgra_);
    preview_premul_bgra_ = next_premul;

    const bool bounds_changed = (preview_rc != last_preview_bounds_px_);
    if (!bounds_changed && !color_changed && preview_visible_) {
        return;
    }

    last_preview_bounds_px_ = preview_rc;
    HWND insert_after = HWND_TOPMOST;
    if (stage_ == Stage::PillHint && pill_window_.IsValid()) {
        insert_after = pill_window_.GetHwnd();
    } else if (IsValid()) {
        insert_after = GetHwnd();
    }
    ::SetWindowPos(
        preview_hwnd_,
        insert_after,
        preview_rc.left,
        preview_rc.top,
        preview_rc.Width(),
        preview_rc.Height(),
        SWP_NOACTIVATE | SWP_NOOWNERZORDER | (preview_visible_ ? 0u : SWP_SHOWWINDOW));
    preview_visible_ = true;

    if (color_changed && !bounds_changed) {
        ::InvalidateRect(preview_hwnd_, nullptr, FALSE);
    }
}

void SnapLayoutOverlay::HideZonePreview() noexcept {
    if (preview_hwnd_ != nullptr && preview_visible_) {
        ::ShowWindow(preview_hwnd_, SW_HIDE);
        preview_visible_ = false;
        last_preview_bounds_px_ = {};
    }
}

void SnapLayoutOverlay::DestroyZonePreview() noexcept {
    if (preview_hwnd_ != nullptr) {
        HWND target = preview_hwnd_;
        preview_hwnd_ = nullptr;
        preview_visible_ = false;
        preview_material_applied_ = false;
        last_preview_bounds_px_ = {};
        if (::IsWindow(target)) {
            ::DestroyWindow(target);
        }
    }
}

LRESULT CALLBACK SnapLayoutOverlay::PreviewWndProc(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        if (cs != nullptr && cs->lpCreateParams != nullptr) {
            ::SetWindowLongPtrW(
                hwnd,
                GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    const auto* self = reinterpret_cast<const SnapLayoutOverlay*>(
        ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = ::BeginPaint(hwnd, &ps);
            if (hdc != nullptr) {
                RECT rc{};
                if (::GetClientRect(hwnd, &rc) != FALSE && rc.right > rc.left && rc.bottom > rc.top) {
                    const uint32_t pixel = (self != nullptr) ? self->preview_premul_bgra_ : 0u;
                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = 1;
                    bmi.bmiHeader.biHeight = -1;
                    bmi.bmiHeader.biPlanes = 1;
                    bmi.bmiHeader.biBitCount = 32;
                    bmi.bmiHeader.biCompression = BI_RGB;
                    ::StretchDIBits(
                        hdc,
                        0,
                        0,
                        rc.right - rc.left,
                        rc.bottom - rc.top,
                        0,
                        0,
                        1,
                        1,
                        &pixel,
                        &bmi,
                        DIB_RGB_COLORS,
                        SRCCOPY);
                }
            }
            ::EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            break;
    }

    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void SnapLayoutOverlay::TeardownSessionAndReleaseGpu() noexcept {
    if (poll_timer_id_ != 0) {
        ::KillTimer(nullptr, poll_timer_id_);
        poll_timer_id_ = 0;
    }

    drag_hwnd_ = nullptr;
    drag_thread_id_ = 0;
    drag_start_monitor_ = nullptr;
    drag_start_cursor_pt_ = {};
    drag_start_window_rect_ = {};
    started_zoomed_or_snapped_ = false;
    custom_drag_active_ = false;
    edge_snap_hover_ = EdgeSnapHover::None;
    non_movesize_ticks_ = 0;

    stage_ = Stage::Hidden;
    active_mon_ = {};
    overlay_bounds_px_ = {};
    material_applied_ = false;
    backdrop_active_ = false;
    hovered_group_ = -1;
    hovered_zone_ = -1;

    // Match QuickSettingsWindow::HideFlyout order:
    // 1. Hide HWNDs first so DWM immediately detaches foreground/backdrop composition surfaces.
    // 2. Suspend SwapChain/DComp resources (which flushes D3D11/D2D and calls TrimDxgiDevice)
    //    while keeping lightweight hidden HWNDs warm to avoid per-drag window creation churn.
    HideZonePreview();
    preview_material_applied_ = false;
    if (pill_window_.IsValid() && pill_window_.IsVisible()) {
        pill_window_.Hide();
    }
    if (pill_surface_.IsValid() && !pill_surface_.IsSuspended()) {
        pill_surface_.SuspendSurfaceResources();
    }
    if (IsValid() && IsVisible()) {
        Hide();
    }
    if (surface_.IsValid() && !surface_.IsSuspended()) {
        surface_.SuspendSurfaceResources();
    }
}

std::optional<LRESULT> SnapLayoutOverlay::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        default:
            break;
    }
    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void SnapLayoutOverlay::OnDpiChanged(uint32_t /*new_dpi*/, const RectI& /*suggested_rect*/) {
    // Overlay bounds & DPI are always computed explicitly from the target monitor in
    // EnsureOverlayWindowAndSurface(); suppress Win32Window::OnDpiChanged() so Windows'
    // suggested_rect never double-scales or shifts the bar across monitors.
}

void SnapLayoutOverlay::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (stage_ != Stage::Hidden && surface_.IsValid() && !surface_.IsSuspended()) {
        RenderOverlay();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::host
