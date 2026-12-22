#pragma once

#include "os/pch.h"
#include "SettingsDialogWindow.h"
#include "DiagnosticBundleExporter.h"
#include "common/I18n.h"
#include "common/Logger.h"
#include "os/services/AudioEndpointService.h"
#include "os/system/PowerAndSession.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/ShellContextExtensionManager.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ItemCheckboxPainter.h"
#include "ui/controls/MessageDialogWindow.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/ScrollBarControl.h"

#include <knownfolders.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shlobj.h>
#include <shobjidl.h>


namespace liteshell::modules {

namespace settings_detail {

inline constexpr wchar_t kSettingsWindowClass[] = L"LiteShell_SettingsWnd";
inline constexpr wchar_t kUninstallDialogWindowClass[] = L"LiteShell_UninstallDialogWnd";
inline constexpr float kRecentThumbRadiusPx = 10.0f;
struct WallpaperPreviewLayout {
    float row_height_dip = 144.0f;
    float main_x = 0.0f;
    float main_y_rel = 12.0f;
    float main_w = 200.0f;
    float main_h = 112.0f;
    bool show_portrait = false;
    float port_x = 0.0f;
    float port_w = 0.0f;
    float port_h = 112.0f;
    float btn_x = 0.0f;
    float btn_y_rel = 57.0f;
    float btn_w = 104.0f;
    float btn_h = 30.0f;
};
[[nodiscard]] WallpaperPreviewLayout ComputeWallpaperPreviewLayout(
    float card_left,
    float card_right,
    float primary_aspect_raw,
    bool has_secondary,
    float desired_btn_w) noexcept;
struct AboutHeroThumbSizeDip {
    float row_h = 72.0f;
    float thumb_w = 112.0f;
    float thumb_h = 63.0f;
};
[[nodiscard]] AboutHeroThumbSizeDip ComputeAboutHeroThumbSizeDip(
    const core::MonitorOrientationAspect& orient) noexcept;
void RecordPortraitHistoryEntry(std::vector<std::wstring>& history, const std::wstring& path);
template <typename AppendFn>
void AppendBuiltinDesktopWallpapers(AppendFn&& append_fn) {
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    if (len == 0u || len >= std::size(win_dir)) {
        return;
    }
    const std::wstring root(win_dir, len);
    static constexpr std::array<const wchar_t*, 6> kBuiltinRelPaths = {
        L"\\Web\\Wallpaper\\Windows\\img0.jpg",
        L"\\Web\\Wallpaper\\Windows\\img19.jpg",
        L"\\Web\\Wallpaper\\ThemeA\\img20.jpg",
        L"\\Web\\Wallpaper\\ThemeB\\img24.jpg",
        L"\\Web\\Wallpaper\\ThemeC\\img28.jpg",
        L"\\Web\\Wallpaper\\ThemeD\\img32.jpg",
    };
    for (const wchar_t* rel : kBuiltinRelPaths) {
        append_fn(root + rel);
    }
}
template <typename AppendFn>
void AppendBuiltinLockScreenWallpapers(AppendFn&& append_fn) {
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    if (len == 0u || len >= std::size(win_dir)) {
        return;
    }
    const std::wstring root(win_dir, len);
    for (int img_num = 100; img_num <= 105; ++img_num) {
        append_fn(std::format(L"{}\\Web\\Screen\\img{}.jpg", root, img_num));
    }
}
void StampSettingsWindowAumid(HWND hwnd) noexcept;
[[nodiscard]] HICON CreateNativeSettingsWindowIcon(int size_px) noexcept;
inline constexpr wchar_t kPersonalizeRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
inline constexpr UINT_PTR kResolutionRevertTimerId = 0x5101;
inline constexpr UINT_PTR kInlineToastTimerId = 0x5102;
inline constexpr UINT_PTR kTabRegRefreshTimerId = 0x5103;
inline constexpr UINT_PTR kDeviceChangeRefreshTimerId = 0x5104;
inline constexpr UINT kMsgTabRegChanged = WM_APP + 0x41;
inline constexpr int32_t kResolutionRevertTimeoutSeconds = 15;
inline constexpr float kHeaderHeightDip = 46.0f;
inline constexpr float kDefaultSidebarWidthDip = 186.0f;
inline constexpr float kMinSidebarWidthDip = 152.0f;
inline constexpr float kMaxSidebarWidthDip = 224.0f;
inline constexpr float kCloseBtnWidthDip = 44.0f;
inline constexpr float kCloseBtnHeightDip = 32.0f;
inline constexpr float kCaptionBtnWidthDip = 46.0f;
inline constexpr float kCaptionBtnHeightDip = 32.0f;
inline constexpr float kNavRowHeightDip = 36.0f;
inline constexpr float kNavRowGapDip = 3.0f;
inline constexpr float kNavDividerHeightDip = 12.0f;
inline constexpr float kNavHorzInsetDip = 10.0f;
inline constexpr float kContentPadHorzDip = 18.0f;
inline constexpr float kMaxCardColumnWidthDip = 920.0f;
inline constexpr float kContentPadTopDip = 6.0f;
inline constexpr float kContentPadBottomDip = 18.0f;
inline constexpr float kSectionHeaderHeightDip = 32.0f;
inline constexpr float kCardRowCompactHeightDip = 48.0f;
inline constexpr float kCardRowHeightDip = 54.0f;
inline constexpr float kCardRowTallHeightDip = 60.0f;
inline constexpr float kCardGapDip = 6.0f;
inline constexpr float kCardRadiusDip = 6.0f;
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
[[nodiscard]] bool EqualsIgnoreCaseAsciiLocal(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] std::wstring ExtractFolderLeafName(std::wstring_view path);
[[nodiscard]] std::wstring ResolveScanRootDisplayTitle(
    const std::wstring& path,
    const std::vector<core::LauncherDefaultScanSource>& defaults);
[[nodiscard]] std::optional<std::wstring> RunShellFileOrFolderDialog(
    HWND owner_hwnd,
    bool pick_folder,
    const std::wstring& title,
    const std::wstring& initial_path,
    bool images_only = true,
    std::wstring_view custom_filter_label = {},
    std::wstring_view custom_filter_spec = {});
[[nodiscard]] uint8_t FloatChannelToByte(float c) noexcept;
[[nodiscard]] std::string FormatColorHex(ColorRgba color);
[[nodiscard]] std::wstring FormatColorHexW(ColorRgba color);
[[nodiscard]] bool SameRgbBytes(ColorRgba a, ColorRgba b) noexcept;
struct HsvColor {
    float h = 0.0f; // [0, 360)
    float s = 0.0f; // [0, 1]
    float v = 0.0f; // [0, 1]
};
[[nodiscard]] HsvColor RgbToHsv(ColorRgba color) noexcept;
[[nodiscard]] ColorRgba HsvToRgb(float h, float s, float v) noexcept;
[[nodiscard]] std::optional<ColorRgba> ParseHexColorW(std::wstring_view raw) noexcept;
[[nodiscard]] std::optional<uint8_t> ParseByteChannelW(std::wstring_view raw) noexcept;
inline constexpr size_t kColorPickerPresetCount = 8;
[[nodiscard]] const std::array<ColorRgba, kColorPickerPresetCount>& GetAccentColorPresets() noexcept;
[[nodiscard]] const std::array<ColorRgba, kColorPickerPresetCount>& GetSolidWallpaperPresets() noexcept;
[[nodiscard]] std::wstring_view FormatWallpaperFitLabel(core::WallpaperFitMode fit) noexcept;
[[nodiscard]] const char* WallpaperFitModeToConfigString(core::WallpaperFitMode fit) noexcept;
[[nodiscard]] std::wstring_view FormatOrientationLabel(uint32_t orientation) noexcept;
[[nodiscard]] std::wstring FormatPowerPerformanceModeLabel(os::PowerPerformanceMode mode);
[[nodiscard]] std::wstring FormatTimeoutSecondsLabel(uint32_t seconds);
[[nodiscard]] std::wstring FormatEnergySaverThresholdLabel(uint32_t percent);
[[nodiscard]] std::wstring_view FormatTouchpadSensitivityLabel(uint32_t level) noexcept;
[[nodiscard]] std::wstring FormatTouchpadCursorSpeedLabel(uint32_t speed);
[[nodiscard]] std::wstring_view FormatTouchpadScrollDirectionLabel(bool reversed) noexcept;
[[nodiscard]] std::wstring FormatPrinterSubtitle(const os::PrinterEntry& printer);
[[nodiscard]] std::wstring_view FormatDoublePinyinSchemeLabel(uint32_t scheme) noexcept;
[[nodiscard]] std::wstring FormatInputProfilesSummary(const os::InputSettingsSnapshot& snap);
[[nodiscard]] std::wstring FormatInputOverrideLabel(const os::InputSettingsSnapshot& snap);
void LaunchHardwareTool(std::wstring target, std::wstring arguments = {});
[[nodiscard]] std::filesystem::path ResolveDeployedUninstallScriptPath();
[[nodiscard]] std::wstring QueryDefaultScreenshotsDirDisplay();
[[nodiscard]] std::wstring QueryDefaultScreenRecordingsDirDisplay();
[[nodiscard]] std::wstring FormatClipboardLimitLabel(uint32_t max_items);

} // namespace settings_detail

class SettingsDialogWindow::SettingsRootWidget final : public ui::Widget {
    friend class SettingsDialogWindow;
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
        AboutHero,
        AboutSpecCards,
        SpecGrid,
        HotspotEditCard,
        WifiConnectCard,
        AdapterIpDnsEditCard,
        VpnAddCard,
        WallpaperPreview,
        WallpaperGallery,
    };
    struct SpecField {
        std::wstring label;
        std::wstring value;
        bool full_width = false;
        std::wstring copy_value; // Optional override copied to clipboard (e.g. unmasked password)
        std::wstring sub_value;  // Optional secondary line (used by AboutSpecCards tiles)
        RectF hit_rect_dip{}; // In content-scroll coordinates (y includes row.top_dip)
    };
    struct InlineActionBtn {
        std::wstring label;
        std::wstring tooltip;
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
    struct WallpaperGalleryTile {
        std::wstring path;
        size_t recent_index = 0;
        bool is_active = false;
        RectF hit_rect_dip{}; // In content-scroll coordinates
    };
    struct SettingRow {
        RowKind kind = RowKind::Toggle;
        std::string anchor_key;
        std::wstring title;
        std::wstring subtitle;
        std::wstring badge_text;
        uint8_t badge_tone = 0; // 0=Accent, 1=Success, 2=Warning, 3=Danger, 4=Neutral
        std::wstring right_meta_text;
        bool secondary_title = false;
        std::wstring hero_meta_text;
        std::vector<SpecField> spec_fields;
        bool spec_single_column = false;
        bool spec_inline_kv = false;
        bool spec_frameless = false;
        float top_dip = 0.0f;
        float height_dip = settings_detail::kCardRowHeightDip;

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

        // Personalization wallpaper & lock screen preview / recent-5 gallery
        std::vector<WallpaperGalleryTile> gallery_tiles;
        bool wallpaper_preview_is_solid = false;
        bool wallpaper_preview_has_portrait = false;
        bool wallpaper_preview_is_lock_screen = false;
        bool gallery_is_lock_screen = false;
        bool gallery_targets_portrait = false;
        ColorRgba wallpaper_preview_solid_color{};

        // Inline buttons / dropdowns / color pill buttons
        std::vector<InlineActionBtn> buttons;

        // Optional inline progress bar along bottom edge of card (negative = hidden, 0..1 = ratio)
        float progress_ratio = -1.0f;
        uint8_t progress_tone = 0; // 0=Accent, 2=Warning, 3=Danger
        bool exclude_from_unified_width = false;
        bool stack_header_buttons = false;
        bool requires_elevation = false;
        bool row_clickable = false;
        bool row_expanded = false;
        bool reserve_chevron_indent = false;
        std::function<void()> on_row_click;
        uint8_t alert_tone = 0;  // 0=Normal row, 1=Warning glyph, 2=Error glyph
        core::FluentIconGlyph leading_icon = core::FluentIconGlyph::None;
        bool leading_icon_accent = false;
        bool leading_icon_lock_badge = false;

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
            MinimizeButton,
            CloseButton,
            NavItem,
            RowSegment,
            RowToggle,
            RowCheckbox,
            RowButton,
            RowBody,
            SpecGridCell,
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
            WallpaperGalleryItem,
        };

        Zone zone = Zone::None;
        size_t primary_index = 0;
        size_t secondary_index = 0;

        bool operator==(const HitTarget&) const noexcept = default;
    };
    explicit SettingsRootWidget(SettingsDialogWindow* owner);
    void SetColorPickerInputsVisible(bool visible);
    void OpenTextPromptModal(
        OverlayModalKind kind,
        const std::wstring& initial_text,
        size_t max_len);
    void CommitTextPromptModal();
    void OpenColorPickerModal(ColorPickerTarget target, ColorRgba initial_color);
    void ReleaseColorPickerGradientCaches() noexcept;
    void CloseActiveModal();
    void OpenActiveHoursPickerModal(
        int32_t start_hour,
        int32_t end_hour,
        SettingsDialogWindow::TimeRangePickerTarget target =
            SettingsDialogWindow::TimeRangePickerTarget::WuActiveHours);
    void CommitActiveHoursPickerModal();
    void CommitColorPickerModal();
    void ClearAllRows() noexcept;
    void ReleaseCornerSpriteCache() noexcept;
    [[nodiscard]] static constexpr RectF UnionRectF(const RectF& a, const RectF& b) noexcept {
        if (a.IsEmpty()) {
            return b;
        }
        if (b.IsEmpty()) {
            return a;
        }
        return RectF{
            (std::min)(a.left, b.left),
            (std::min)(a.top, b.top),
            (std::max)(a.right, b.right),
            (std::max)(a.bottom, b.bottom),
        };
    }
    [[nodiscard]] RectF GetHitTargetBoundsLocal(const HitTarget& hit) const;
    void InvalidateHitTargetDiff(
        const HitTarget& a,
        const HitTarget& b,
        bool include_scrollbar = false);
    [[nodiscard]] static bool IsContentAreaZone(HitTarget::Zone zone) noexcept;
    void InvalidateContentViewport();
    [[nodiscard]] IDWriteTextFormat* GetCenteredTextFormat(
        core::BrushAndFontCache* brushes,
        core::TextFormatRole role) const noexcept;
    void ResetScroll() noexcept;
    void ScrollToBottom() noexcept;
    void ScrollToUpdatesSection() noexcept;
    void ScrollToNotificationsSection() noexcept;
    void NavigateToAnchorKey(const std::string& anchor_key);
    [[nodiscard]] bool IsRebuildingRows() const noexcept { return rebuilding_rows_; }
    void RebuildRows();
    void Arrange(const RectF& final_rect_dip) override;
    void SetWindowMaximizedState(bool maximized) noexcept;
    void SetMaximizeButtonNcState(bool hovered, bool pressed) noexcept;
    [[nodiscard]] bool IsResizableMode() const noexcept;
    [[nodiscard]] RectF GetCloseButtonRectLocal() const noexcept;
    [[nodiscard]] RectF GetMaximizeButtonRectLocal() const noexcept;
    [[nodiscard]] RectF GetMinimizeButtonRectLocal() const noexcept;
    [[nodiscard]] LRESULT HitTestHeaderNonClient(PointF pt_dip) const noexcept;
    [[nodiscard]] bool IsHeaderDragPoint(PointF pt_dip) const noexcept;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    [[nodiscard]] bool IsTextTruncatedDip(
        std::wstring_view text,
        core::TextFormatRole role,
        float avail_w_dip,
        float avail_h_dip) const noexcept;
    [[nodiscard]] static float ComputeInlineButtonTextAvailWidthDip(
        const InlineActionBtn& btn,
        float btn_w_dip) noexcept;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    void OnKeyDown(ui::KeyEvent& event) override;
    [[nodiscard]] static bool IsConfirmModalKind(OverlayModalKind kind) noexcept;
    [[nodiscard]] static bool IsSafeDefaultCancelModal(OverlayModalKind kind, DialogMode mode) noexcept;
    void ResetModalFocus() noexcept;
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
        std::array<RectF, settings_detail::kColorPickerPresetCount> preset_rects{};
        RectF cancel_btn_rc{};
        RectF apply_btn_rc{};
    };
    [[nodiscard]] ColorPickerLayout ComputeColorPickerLayout(const RectF& local) const noexcept;
    struct WifiConnectCardMetrics {
        bool has_primary = false;
        bool has_security_pills = false;
        bool has_password = false;
        float primary_label_y = 0.0f;
        float primary_edit_y = 0.0f;
        float sec_label_y = 0.0f;
        float sec_pills_y = 0.0f;
        float pwd_label_y = 0.0f;
        float pwd_edit_y = 0.0f;
        float error_y = 0.0f;
        float action_y = 0.0f;
        float total_h = 0.0f;
    };
    [[nodiscard]] std::wstring ResolveActiveWifiConnectError() const;
    [[nodiscard]] WifiConnectCardMetrics ComputeWifiConnectCardMetrics() const;
    void InitWifiConnectInputs();
    void EnterWifiPasswordConnectMode(const std::wstring& ssid, uint32_t auth_algo);
    void EnterWifiEnterpriseConnectMode(const std::wstring& ssid);
    void EnterWifiHiddenConnectMode();
    void ExitWifiConnectMode(bool rebuild_and_focus = true);
    void CommitWifiConnect();
    void ArrangeWifiConnectInputs();
    void InitHotspotEditInputs();
    [[nodiscard]] static bool ValidateHotspotSsidUtf8(std::wstring_view ssid) noexcept;
    [[nodiscard]] static bool ValidateHotspotWpa2Passphrase(std::wstring_view passphrase) noexcept;
    [[nodiscard]] static std::vector<os::HotspotBand> GetEditableHotspotBands(
        const os::RadioNetworkSnapshot& net,
        os::HotspotBand editing_band);
    [[nodiscard]] static std::wstring_view FormatHotspotBandDisplay(os::HotspotBand band) noexcept;
    [[nodiscard]] static std::wstring_view FormatHotspotBandShort(os::HotspotBand band) noexcept;
    void EnterHotspotEditMode();
    void ExitHotspotEditMode(bool rebuild_and_focus = true);
    void CommitHotspotEdit();
    void ArrangeHotspotEditInputs();
    void InitNetAdvEditInputs();
    void EnterNetIpDnsEditMode(
        SettingsDialogWindow::NetEditMode mode,
        const os::AdapterNetDetails& d,
        bool is_wifi);
    void ExitNetIpDnsEditMode(bool rebuild = true);
    void CommitNetIpDnsEdit();
    void ArrangeNetAdvEditInputs();
    void InitVpnAddInputs();
    void EnterVpnAddMode();
    void ExitVpnAddMode(bool rebuild = true);
    void CommitVpnAdd();
    void ArrangeVpnAddInputs();
    void InitColorPickerInputs();
    void LayoutColorPickerInputs();
    void SyncColorPickerInputs(const ui::InlineEditBox* skip_box);
    void ApplyRgbFromPickerInput(ColorRgba color, const ui::InlineEditBox* skip_box);
    void UpdateColorPickerFromSvPoint(PointF pt_dip);
    void UpdateColorPickerFromHuePoint(PointF pt_dip);
    [[nodiscard]] static bool IsInteractiveZone(HitTarget::Zone z) noexcept;
    [[nodiscard]] float GetSidebarWidthDip() const noexcept;
    [[nodiscard]] std::pair<float, float> GetCardColumnBoundsDip(const RectF& vp) const noexcept;
    [[nodiscard]] RectF GetContentViewportRect() const noexcept;
    [[nodiscard]] float GetMaxScrollDip() const noexcept;
    void ClampScroll();
    [[nodiscard]] bool HasScrollbar() const noexcept;
    [[nodiscard]] RectF GetScrollbarTrackRect(const RectF& vp) const noexcept;
    [[nodiscard]] RectF GetScrollbarThumbRect(const RectF& track) const noexcept;
    [[nodiscard]] static constexpr bool HasNavDividerBefore(NavTab tab) noexcept {
        return tab == NavTab::LiteShell;
    }
    [[nodiscard]] RectF GetNavItemRect(size_t nav_idx) const noexcept;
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
    [[nodiscard]] int32_t GetActiveHoursSpan() const noexcept;
    [[nodiscard]] bool IsActiveHoursSpanValid() const noexcept;
    void StepActiveHour(int col, int delta) noexcept;
    [[nodiscard]] ActiveHoursPickerLayout ComputeActiveHoursPickerLayout(const RectF& local) const noexcept;
    static constexpr float kModalFooterHeightDip = 68.0f;
    [[nodiscard]] RectF GetModalCardRect(const RectF& local) const noexcept;
    struct SimpleConfirmLayout {
        RectF cancel_btn_rc{};
        RectF confirm_btn_rc{};
        float footer_top_y = 0.0f;
    };
    [[nodiscard]] static SimpleConfirmLayout ComputeSimpleConfirmLayout(const RectF& body_rc) noexcept;
    struct WifiQrLayout {
        RectF pwd_box_rc{};
        RectF close_btn_rc{};
    };
    [[nodiscard]] static WifiQrLayout ComputeWifiQrLayout(const RectF& body_rc) noexcept;
    struct UninstallBodyLayout {
        RectF toggle_row_rc{};
        RectF toggle_pill_rc{};
        RectF cancel_btn_rc{};
        RectF confirm_btn_rc{};
        float footer_top_y = 0.0f;
    };
    [[nodiscard]] static UninstallBodyLayout ComputeUninstallBodyLayout(const RectF& body_rc) noexcept;
    [[nodiscard]] RectI LocalDipToScreenPx(const RectF& local_rc_dip) const noexcept;
    void AddSectionHeader(
        std::wstring title,
        std::vector<InlineActionBtn> header_actions = {},
        std::wstring subtitle = {},
        bool stack_actions_below = false);
    void BuildPersonalizationTab(
        const core::AppConfig& app_cfg,
        const core::ThemeConfig& theme_cfg);
    void BuildTaskbarAndPanelsTab(const core::AppConfig& app_cfg);
    void BuildLauncherTab(const core::AppConfig& app_cfg);
    void BuildDisplayTab();
    void BuildDevicesTab();
    void ShowDefenderCpuLoadMenu(uint8_t current_pct, const RectI& anchor_px);
    void ShowDefenderSamplesConsentMenu(uint8_t current_mode, const RectI& anchor_px);
    void BuildPrivacySection();
    void BuildSecurityTab();
    void ShowWuPauseDropdownMenu(const RectI& anchor_px);
    void ShowWuDeferQualityDropdownMenu(int32_t current_days, const RectI& anchor_px);
    void BuildWindowsUpdateTab();
    void BuildPowerSection();
    [[nodiscard]] static std::wstring FormatStorageBytes(uint64_t bytes);
    void BuildGraphicsSection();
    void BuildStorageSection();
    void BuildBluetoothSection();
    void BuildLanguageAndInputSection();
    void BuildTimeAndLanguageTab(const core::AppConfig& app_cfg);
    void BuildNetworkTab();
    void BuildAboutTab();
    void BuildLiteShellTab(const core::AppConfig& app_cfg);
    void EnsureSharedPopupReady();
    [[nodiscard]] float ComputeDropdownMenuMinWidthDip(const RectI& anchor_px) const noexcept;
    [[nodiscard]] static std::wstring_view FormatLogLevelLabel(LogLevel level) noexcept;
    void ShowLogLevelDropdownMenu(LogLevel current_level, const RectI& anchor_px);
    void ShowDepthDropdownMenu(size_t root_idx, int32_t current_depth, const RectI& anchor_px);
    std::wstring FormatClockDateFormatLabel(std::string_view fmt_key, bool pad_zero) const;
    void ShowClockDateFormatDropdownMenu(
        const std::string& current_fmt,
        bool pad_zero,
        const RectI& anchor_px);
    void ShowClipboardLimitDropdownMenu(uint32_t current_limit, const RectI& anchor_px);
    void ShowRecordingGpuDropdownMenu(const std::string& current_gpu_id, const RectI& anchor_px);
    void ShowMonitorDropdownMenu(const RectI& anchor_px);
    void ShowRefreshRateDropdownMenu(const RectI& anchor_px);
    void ShowColorProfileDropdownMenu(const RectI& anchor_px);
    void ShowWallpaperFitDropdownMenu(core::WallpaperFitMode current_fit, const RectI& anchor_px);
    void ShowDpiScaleDropdownMenu(const RectI& anchor_px);
    void ShowOrientationDropdownMenu(const RectI& anchor_px);
    void ShowPowerModeDropdownMenu(
        os::PowerPerformanceMode current_mode,
        const RectI& anchor_px,
        std::function<void(os::PowerPerformanceMode)> on_pick);
    void ShowPowerTimeoutDropdownMenu(
        uint32_t current_sec,
        const RectI& anchor_px,
        std::function<void(uint32_t)> on_pick);
    void ShowEnergySaverThresholdDropdownMenu(
        uint32_t current_pct,
        const RectI& anchor_px,
        std::function<void(uint32_t)> on_pick);
    void ShowResolutionDropdownMenu(const RectI& anchor_px);
    void ShowDisplayTopologyDropdownMenu(const RectI& anchor_px);
    void ShowNotificationTimeoutDropdownMenu(uint32_t current_ms, const RectI& anchor_px);
    [[nodiscard]] static std::wstring FormatPowerButtonActionLabel(os::PowerButtonAction act);
    void ShowPowerButtonActionDropdownMenu(
        os::PowerButtonAction current,
        bool is_lid,
        bool on_battery,
        const RectI& anchor_px);
    void ShowConsoleLockDropdownMenu(bool current, bool on_battery, const RectI& anchor_px);
    void ShowStorageSenseCadenceMenu(uint32_t current, const RectI& anchor_px);
    void ShowStorageSenseDaysMenu(uint32_t current, bool is_downloads, const RectI& anchor_px);
    void ShowMouseSpeedDropdownMenu(const RectI& anchor_px);
    void ShowMouseWheelLinesDropdownMenu(const RectI& anchor_px);
    void ShowMouseDoubleClickDropdownMenu(const RectI& anchor_px);
    void ShowKeyboardDelayDropdownMenu(const RectI& anchor_px);
    void ShowKeyboardSpeedDropdownMenu(const RectI& anchor_px);
    void ShowCaretBlinkDropdownMenu(const RectI& anchor_px);
    void ShowTimeZoneDropdownMenu(const RectI& anchor_px);
    void ApplyTouchpadMutation(std::function<void(os::TouchpadSettingsSnapshot&)> mutator);
    void ShowTouchpadSensitivityDropdownMenu(const RectI& anchor_px);
    void ShowTouchpadCursorSpeedDropdownMenu(const RectI& anchor_px);
    void ShowTouchpadScrollDirectionDropdownMenu(const RectI& anchor_px);
    void ShowAddInputProfileMenu(const RectI& anchor_px);
    void ShowInputOverrideDropdownMenu(const RectI& anchor_px);
    void ShowDoublePinyinSchemeDropdownMenu(const RectI& anchor_px);
    void ShowChsMaxCandidatesDropdownMenu(bool is_wubi, const RectI& anchor_px);
    void ShowPrinterManageMenu(
        const std::wstring& printer_name,
        bool is_default,
        const RectI& anchor_px);
    struct NavMeta {
        core::FluentIconGlyph icon;
        std::wstring_view zh;
        std::wstring_view en;
    };
    static constexpr std::array<NavMeta, static_cast<size_t>(NavTab::Count)> kNavTabs = {{
        {core::FluentIconGlyph::Personalize, L"个性化", L"Personalization"},
        {core::FluentIconGlyph::TaskbarPanels, L"任务栏与面板", L"Taskbar & panels"},
        {core::FluentIconGlyph::SecondScreen, L"显示与设备", L"Display & hardware"},
        {core::FluentIconGlyph::Bluetooth, L"蓝牙与连接", L"Bluetooth & connections"},
        {core::FluentIconGlyph::Wifi, L"网络", L"Network"},
        {core::FluentIconGlyph::Clock, L"时间与语言", L"Time & language"},
        {core::FluentIconGlyph::ShieldAdmin, L"隐私和安全性", L"Privacy & security"},
        {core::FluentIconGlyph::WindowsUpdate, L"Windows 更新", L"Windows Update"},
        {core::FluentIconGlyph::Info, L"关于", L"About"},
        {core::FluentIconGlyph::AllApps, L"内置工具", L"Built-in tools"},
        {core::FluentIconGlyph::Settings, L"LiteShell", L"LiteShell"},
    }};
    [[nodiscard]] static std::vector<NavTab> GetVisibleNavTabs();
    [[nodiscard]] float EstimateTextWidthDip(
        std::wstring_view text,
        float per_ascii_dip = 7.2f,
        core::TextFormatRole role = core::TextFormatRole::Caption) const noexcept;
    [[nodiscard]] float ComputeSidebarWidthDip() const noexcept;
    struct PowerGridMetrics {
        float label_col_w = 160.0f;
        float col_gap = 12.0f;
        float val_col_w = 120.0f;
        float btn_w = 116.0f;
    };
    [[nodiscard]] static PowerGridMetrics ComputePowerGridMetrics(float inner_w) noexcept;
    [[nodiscard]] float ComputeInlineButtonWidthDip(const InlineActionBtn& btn) const noexcept;
    void LayoutRowCoordinates();
    [[nodiscard]] HitTarget HitTestAt(PointF pt) const noexcept;
    void ActivateHitTarget(const HitTarget& hit);
    void PaintHeaderBar(
        const ui::PaintContext& ctx,
        const RectF& local,
        std::wstring_view title_text,
        core::FluentIconGlyph icon_glyph) const;
    void PaintNavigationSidebar(
        const ui::PaintContext& ctx,
        const RectF& /*local*/,
        bool is_dark) const;
    void PaintToggleSwitch(
        const ui::PaintContext& ctx,
        const RectF& rc,
        bool is_on,
        bool is_hovered,
        bool is_dark,
        bool flat_rect = false,
        bool is_enabled = true) const;
    void PaintInlineButton(
        const ui::PaintContext& ctx,
        const InlineActionBtn& btn,
        const RectF& rc,
        bool hovered,
        bool pressed,
        bool is_dark,
        bool flat_rect = false) const;
    void PaintContentViewport(
        const ui::PaintContext& ctx,
        const RectF& /*local*/,
        bool is_dark) const;
    enum class ModalBtnStyle : uint8_t {
        Secondary = 0,
        Primary,
        Danger,
    };
    [[nodiscard]] static ColorRgba AdjustModalColorBrightness(const ColorRgba& c, float delta) noexcept;
    [[nodiscard]] static ColorRgba ResolveModalHighContrastFg(const ColorRgba& bg) noexcept;
    static void DrawModalFocusRing(
        const ui::PaintContext& ctx,
        const RectF& target_rc,
        float target_radius_dip,
        bool is_dark);
    static void PaintModalFooterBand(
        const ui::PaintContext& ctx,
        const RectF& card_rc,
        float corner_radius_dip,
        bool is_dark);
    void PaintModalActionButton(
        const ui::PaintContext& ctx,
        std::wstring_view label,
        ModalBtnStyle style,
        const RectF& rc,
        bool hovered,
        bool pressed,
        bool focused,
        bool is_dark) const;
    void ApplyModalBodyLineSpacing(IDWriteTextLayout* layout) const noexcept;
    void PaintUninstallCardBody(
        const ui::PaintContext& ctx,
        const RectF& body_rc,
        bool is_dark) const;
    void PaintTextPromptBody(
        const ui::PaintContext& ctx,
        const RectF& body_rc,
        std::wstring_view desc_text,
        std::wstring_view cancel_label,
        std::wstring_view confirm_label,
        core::FluentIconGlyph /*confirm_icon*/,
        bool is_dark) const;
    void PaintSimpleConfirmBody(
        const ui::PaintContext& ctx,
        const RectF& body_rc,
        std::wstring_view desc_text,
        std::wstring_view cancel_label,
        std::wstring_view confirm_label,
        ModalBtnStyle confirm_style,
        ModalBtnStyle cancel_style,
        bool is_dark) const;
    void PaintColorPickerModal(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const;
    void PaintActiveHoursPickerModal(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const;
    void PaintModalOverlay(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const;
    void PaintInlineToast(
        const ui::PaintContext& ctx,
        const RectF& local,
        bool is_dark) const;
    SettingsDialogWindow* owner_ = nullptr;
    std::vector<SettingRow> rows_;
    std::optional<size_t> updates_section_row_index_;
    std::optional<size_t> notifications_section_row_index_;
    bool rebuilding_rows_ = false;
    float sidebar_width_dip_ = settings_detail::kDefaultSidebarWidthDip;
    float content_height_dip_ = 0.0f;
    float scroll_y_dip_ = 0.0f;
    bool touchpad_gestures_expanded_ = false;
    bool input_profiles_expanded_ = false;
    bool input_advanced_expanded_ = false;
    bool input_pinyin_expanded_ = false;
    bool input_wubi_expanded_ = false;
    bool update_notes_expanded_ = false;
    bool dnd_rules_expanded_ = false;
    bool context_menu_ext_expanded_ = false;
    bool storage_sense_expanded_ = false;
    bool desktop_icons_expanded_ = false;
    bool launcher_roots_expanded_ = false;
    bool clipboard_component_expanded_ = false;
    bool snip_component_expanded_ = false;
    bool recording_component_expanded_ = false;
    bool ocr_component_expanded_ = false;
    std::array<bool, 3> privacy_cap_expanded_{false, false, false};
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
    std::shared_ptr<ui::InlineEditBox> prompt_edit_;
    std::shared_ptr<ui::Widget> wifi_connect_host_;
    std::shared_ptr<ui::InlineEditBox> wifi_primary_edit_;
    std::shared_ptr<ui::InlineEditBox> wifi_password_edit_;
    std::shared_ptr<ui::Widget> hotspot_edit_host_;
    std::shared_ptr<ui::InlineEditBox> hotspot_ssid_edit_;
    std::shared_ptr<ui::InlineEditBox> hotspot_pwd_edit_;
    std::shared_ptr<ui::Widget> net_adv_edit_host_;
    std::shared_ptr<ui::InlineEditBox> net_edit_f1_;
    std::shared_ptr<ui::InlineEditBox> net_edit_f2_;
    std::shared_ptr<ui::InlineEditBox> net_edit_f3_;
    std::shared_ptr<ui::Widget> vpn_add_host_;
    std::shared_ptr<ui::InlineEditBox> vpn_name_edit_;
    std::shared_ptr<ui::InlineEditBox> vpn_server_edit_;
    std::shared_ptr<ui::InlineEditBox> vpn_user_edit_;
    std::shared_ptr<ui::InlineEditBox> vpn_pwd_edit_;
    std::shared_ptr<ui::InlineEditBox> vpn_psk_edit_;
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
    // Keyboard focus slot for confirmation overlay modals & StandaloneUninstall
    // (explicitly reset by SetActiveModal / OpenInternal; never mutated during paint)
    int modal_focus_slot_ = 1;
    HitTarget hovered_{};
    HitTarget pressed_{};
    bool is_window_maximized_ = false;
    bool nc_max_btn_hovered_ = false;
    bool nc_max_btn_pressed_ = false;
    bool accessibility_expanded_ = false;
    bool keyboard_expanded_ = false;
    struct CornerDiskCacheEntry {
        uint32_t r_px = 0;
        uint32_t premul_bgra = 0;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
    };
    void FillRoundedRectZeroCurve(
        const ui::PaintContext& ctx,
        const D2D1_RECT_F& rect_dip,
        float radius_dip,
        ColorRgba color) const noexcept;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;
    mutable RectF inline_toast_rc_dip_{};
    struct CenteredFormatSlot {
        IDWriteTextFormat* base_fmt = nullptr;
        IDWriteTextFormat* centered_fmt = nullptr;
    };
    mutable std::array<CenteredFormatSlot, 3> centered_format_cache_{};
    mutable ID2D1DeviceContext* corner_sprite_dc_ = nullptr;
    mutable std::vector<CornerDiskCacheEntry> corner_sprite_cache_;
};

} // namespace liteshell::modules
