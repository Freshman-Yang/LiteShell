#include "os/pch.h"
#include "modules/file_manager/FileListViewport.h"
#include "os/system/DriveStorageUtils.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "ui/controls/ItemCheckboxPainter.h"
#include "modules/file_manager/TabBarController.h"
#include "modules/file_manager/ZipArchiveReader.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "common/ImeCompat.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/CloudSyncRootManager.h"
#include "shell_view/PortableDeviceManager.h"
#include <aclapi.h>
#include <sddl.h>

#pragma comment(lib, "advapi32.lib")

namespace liteshell::modules::file_manager {

namespace {

struct ViewportAuxState {
    PointF last_marquee_anchor_doc_dip{-1e9f, -1e9f};
    FileListViewport::CustomOleDragHandler custom_ole_drag_cb;
};

std::mutex g_viewport_aux_mutex;
std::unordered_map<const FileListViewport*, ViewportAuxState> g_viewport_aux_map;

constexpr float kDetailsRowIconSizeDip = 18.0f;
constexpr float kDetailsTextLeftOffsetDip =
    ui::MarqueeSelectionBox::kDetailsLeftMarqueeMarginDip + kDetailsRowIconSizeDip + 8.0f; // 34 DIP

[[nodiscard]] constexpr os::FolderViewSortField ToLauncherSortField(
    shell_view::ShellSortField field) noexcept {
    switch (field) {
        case shell_view::ShellSortField::Size:         return os::FolderViewSortField::Size;
        case shell_view::ShellSortField::ItemType:     return os::FolderViewSortField::ItemType;
        case shell_view::ShellSortField::DateModified: return os::FolderViewSortField::DateModified;
        case shell_view::ShellSortField::DateAdded:    return os::FolderViewSortField::DateCreated;
        case shell_view::ShellSortField::Name:
        default:                                       return os::FolderViewSortField::Name;
    }
}

[[nodiscard]] shell_view::IconSizeTier MapViewModeToIconTier(FileExplorerViewMode mode) noexcept {
    switch (mode) {
        case FileExplorerViewMode::SmallIcons:
            return shell_view::IconSizeTier::Small;
        case FileExplorerViewMode::MediumIcons:
            return shell_view::IconSizeTier::Medium;
        case FileExplorerViewMode::LargeIcons:
            return shell_view::IconSizeTier::Large;
        case FileExplorerViewMode::ExtraLargeIcons:
            return shell_view::IconSizeTier::ExtraLarge;
        case FileExplorerViewMode::Details:
        default:
            return shell_view::IconSizeTier::Small;
    }
}

[[nodiscard]] ui::GridParams MakeGridParamsForMode(FileExplorerViewMode mode) noexcept {
    ui::GridParams gp{};
    gp.flow = ui::GridFlowDirection::RowMajor;
    gp.stretch_columns_to_fill = false;
    switch (mode) {
        case FileExplorerViewMode::SmallIcons:
            gp.cell_width_dip = 76.0f;
            gp.cell_height_dip = 88.0f;
            gp.column_gap_dip = 6.0f;
            gp.row_gap_dip = 6.0f;
            break;
        case FileExplorerViewMode::LargeIcons:
            gp.cell_width_dip = 116.0f;
            gp.cell_height_dip = 132.0f;
            gp.column_gap_dip = 8.0f;
            gp.row_gap_dip = 8.0f;
            break;
        case FileExplorerViewMode::ExtraLargeIcons:
            gp.cell_width_dip = 276.0f;
            gp.cell_height_dip = 308.0f;
            gp.column_gap_dip = 12.0f;
            gp.row_gap_dip = 12.0f;
            break;
        case FileExplorerViewMode::MediumIcons:
        default:
            gp.cell_width_dip = 88.0f;
            gp.cell_height_dip = 100.0f;
            gp.column_gap_dip = 6.0f;
            gp.row_gap_dip = 6.0f;
            break;
    }
    return gp;
}

[[nodiscard]] ui::GridParams MakeStorageTilesGridParams() noexcept {
    // Matches ThisPcDrivesView card geometry (276 x 84 DIP, 12 DIP gap)
    ui::GridParams gp{};
    gp.flow = ui::GridFlowDirection::RowMajor;
    gp.stretch_columns_to_fill = false;
    gp.cell_width_dip = 276.0f;
    gp.cell_height_dip = 84.0f;
    gp.column_gap_dip = 12.0f;
    gp.row_gap_dip = 12.0f;
    return gp;
}

[[nodiscard]] constexpr float LerpFloat(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

[[nodiscard]] std::wstring FormatStorageTileBytesUnit(uint64_t bytes) {
    constexpr double kKB = 1024.0;
    constexpr double kMB = kKB * 1024.0;
    constexpr double kGB = kMB * 1024.0;
    constexpr double kTB = kGB * 1024.0;

    wchar_t buf[64]{};
    const double val = static_cast<double>(bytes);
    if (val >= kTB) {
        ::swprintf_s(buf, L"%.2f TB", val / kTB);
    } else if (val >= kGB) {
        const double gb = val / kGB;
        if (gb >= 100.0) {
            ::swprintf_s(buf, L"%.0f GB", gb);
        } else {
            ::swprintf_s(buf, L"%.1f GB", gb);
        }
    } else if (val >= kMB) {
        const double mb = val / kMB;
        if (mb >= 100.0) {
            ::swprintf_s(buf, L"%.0f MB", mb);
        } else {
            ::swprintf_s(buf, L"%.1f MB", mb);
        }
    } else if (val >= kKB) {
        ::swprintf_s(buf, L"%.0f KB", val / kKB);
    } else {
        ::swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

[[nodiscard]] bool ShouldUseDateAddedColumn(const DirectorySnapshot* snap) noexcept {
    if (snap == nullptr) {
        return false;
    }
    return snap->sort_field == shell_view::ShellSortField::DateAdded ||
           (snap->is_downloads_root && snap->sort_field != shell_view::ShellSortField::DateModified);
}

[[nodiscard]] shell_view::ShellSortField ColumnKindToSortField(
    FileListDetailsColumnKind kind,
    bool use_date_added = false) noexcept {
    switch (kind) {
        case FileListDetailsColumnKind::CloudStatus:
            return shell_view::ShellSortField::CloudStatus;
        case FileListDetailsColumnKind::Location:
            return shell_view::ShellSortField::Location;
        case FileListDetailsColumnKind::Date:
            return use_date_added
                ? shell_view::ShellSortField::DateAdded
                : shell_view::ShellSortField::DateModified;
        case FileListDetailsColumnKind::Type:
            return shell_view::ShellSortField::ItemType;
        case FileListDetailsColumnKind::Size:
            return shell_view::ShellSortField::Size;
        case FileListDetailsColumnKind::Name:
        default:
            return shell_view::ShellSortField::Name;
    }
}

[[nodiscard]] constexpr StringId GetColumnHeaderTitleId(
    FileListDetailsColumnKind kind,
    bool use_date_added) noexcept {
    switch (kind) {
        case FileListDetailsColumnKind::Name:
            return StringId::FileMgrColName;
        case FileListDetailsColumnKind::CloudStatus:
            return StringId::FileMgrColStatus;
        case FileListDetailsColumnKind::Location:
            return StringId::FileMgrColLocation;
        case FileListDetailsColumnKind::Date:
            return use_date_added ? StringId::FileMgrColDateAdded : StringId::FileMgrColDateModified;
        case FileListDetailsColumnKind::Type:
            return StringId::FileMgrColType;
        case FileListDetailsColumnKind::Size:
        default:
            return StringId::FileMgrColSize;
    }
}

[[nodiscard]] std::wstring_view GetCurrentFolderLocationLabel() noexcept {
    return (I18n::GetLanguage() == Language::EnUS)
        ? std::wstring_view(L"Current folder")
        : std::wstring_view(ZhUiC(L"当前文件夹"));
}

[[nodiscard]] std::wstring ExtractParentDirectoryPath(std::wstring_view full_path) {
    while (full_path.size() > 3 &&
           (full_path.back() == L'\\' || full_path.back() == L'/')) {
        full_path.remove_suffix(1);
    }
    const size_t sep = full_path.find_last_of(L"\\/");
    if (sep == std::wstring_view::npos) {
        return {};
    }
    if (sep == 2 && full_path.size() >= 3 && full_path[1] == L':') {
        return std::wstring(full_path.substr(0, 3));
    }
    if (sep == 0) {
        return {};
    }
    return std::wstring(full_path.substr(0, sep));
}

void DrawCloudStatusColumnIcon(
    const ui::PaintContext& ctx,
    shell_view::CloudSyncState state,
    const RectF& cell_rc,
    float opacity) {
    if (state == shell_view::CloudSyncState::None || ctx.dc == nullptr || ctx.brushes == nullptr) {
        return;
    }
    const ColorRgba txt_pri = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark = (txt_pri.r > 0.5f);
    const float alpha = std::clamp(opacity * ctx.accumulated_opacity, 0.0f, 1.0f);
    const PointF c = cell_rc.Center();

    if (state == shell_view::CloudSyncState::OnlineOnly) {
        ColorRgba col = is_dark ? ColorRgba::FromHex("#4CC2FF") : ColorRgba::FromHex("#0078D4");
        col.a *= alpha;
        if (auto* b = ctx.brushes->GetOrCreateSolidBrush(col)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Cloud, cell_rc, b, 14.0f);
        }
        return;
    }

    if (state == shell_view::CloudSyncState::SyncPending) {
        ColorRgba col = is_dark ? ColorRgba::FromHex("#4CC2FF") : ColorRgba::FromHex("#0078D4");
        col.a *= alpha;
        if (auto* b = ctx.brushes->GetOrCreateSolidBrush(col)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Refresh, cell_rc, b, 12.5f);
        }
        return;
    }

    if (state == shell_view::CloudSyncState::LocallyAvailable) {
        ColorRgba col = is_dark ? ColorRgba::FromHex("#6CCB5F") : ColorRgba::FromHex("#107C10");
        col.a *= alpha;
        if (auto* b = ctx.brushes->GetOrCreateSolidBrush(col)) {
            const float r = 5.75f;
            ctx.dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(c.x, c.y), r, r), b, 1.35f);
            ctx.dc->DrawLine(
                D2D1::Point2F(c.x - 2.6f, c.y + 0.1f),
                D2D1::Point2F(c.x - 0.6f, c.y + 2.2f),
                b,
                1.35f);
            ctx.dc->DrawLine(
                D2D1::Point2F(c.x - 0.8f, c.y + 2.2f),
                D2D1::Point2F(c.x + 2.8f, c.y - 1.9f),
                b,
                1.35f);
        }
        return;
    }

    if (state == shell_view::CloudSyncState::AlwaysAvailable) {
        ColorRgba bg = is_dark ? ColorRgba::FromHex("#54B054") : ColorRgba::FromHex("#107C10");
        bg.a *= alpha;
        ColorRgba fg = ColorRgba{1.0f, 1.0f, 1.0f, alpha};
        if (auto* bg_b = ctx.brushes->GetOrCreateSolidBrush(bg)) {
            ctx.dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(c.x, c.y), 6.2f, 6.2f), bg_b);
        }
        if (auto* fg_b = ctx.brushes->GetOrCreateSolidBrush(fg)) {
            ctx.dc->DrawLine(
                D2D1::Point2F(c.x - 2.8f, c.y + 0.2f),
                D2D1::Point2F(c.x - 0.6f, c.y + 2.4f),
                fg_b,
                1.45f);
            ctx.dc->DrawLine(
                D2D1::Point2F(c.x - 0.8f, c.y + 2.4f),
                D2D1::Point2F(c.x + 3.0f, c.y - 2.0f),
                fg_b,
                1.45f);
        }
    }
}

[[nodiscard]] std::wstring_view GetEntryColumnText(
    const DirectoryEntry& entry,
    FileListDetailsColumnKind kind,
    bool use_date_added = false) noexcept {
    switch (kind) {
        case FileListDetailsColumnKind::Name:
            return entry.display_name;
        case FileListDetailsColumnKind::CloudStatus:
            return {};
        case FileListDetailsColumnKind::Location:
            return entry.parent_location.empty()
                ? GetCurrentFolderLocationLabel()
                : entry.parent_location;
        case FileListDetailsColumnKind::Date:
            if (use_date_added && !entry.formatted_added_date.empty()) {
                return entry.formatted_added_date;
            }
            return entry.formatted_date;
        case FileListDetailsColumnKind::Type:
            return entry.type_name;
        case FileListDetailsColumnKind::Size:
            return entry.formatted_size;
        default:
            return {};
    }
}

[[nodiscard]] bool HasAnySearchHighlight(const DirectoryEntry& entry) noexcept {
    const size_t name_len = entry.display_name.size();
    return (entry.highlight_length > 0 && static_cast<size_t>(entry.highlight_start) < name_len) ||
           (entry.highlight_length_2 > 0 && static_cast<size_t>(entry.highlight_start_2) < name_len) ||
           (entry.highlight_length_3 > 0 && static_cast<size_t>(entry.highlight_start_3) < name_len);
}

void ApplySearchHighlightToLayout(
    IDWriteTextLayout* layout,
    const DirectoryEntry& entry,
    core::BrushAndFontCache* brushes,
    float content_opacity) {
    if (layout == nullptr || brushes == nullptr || entry.display_name.empty()) {
        return;
    }
    ColorRgba accent_color = brushes->GetBrushColor(ThemeBrushRole::Accent);
    accent_color.a *= content_opacity;
    ID2D1SolidColorBrush* accent_brush = brushes->GetOrCreateSolidBrush(accent_color);
    auto apply_span = [&](uint16_t start, uint16_t length) {
        if (length == 0 || static_cast<size_t>(start) >= entry.display_name.size()) {
            return;
        }
        const size_t clamped_len = (std::min)(
            static_cast<size_t>(length),
            entry.display_name.size() - static_cast<size_t>(start));
        if (clamped_len == 0) {
            return;
        }
        const DWRITE_TEXT_RANGE range{
            static_cast<UINT32>(start),
            static_cast<UINT32>(clamped_len)};
        (void)layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
        if (accent_brush != nullptr) {
            (void)layout->SetDrawingEffect(accent_brush, range);
        }
    };
    apply_span(entry.highlight_start, entry.highlight_length);
    apply_span(entry.highlight_start_2, entry.highlight_length_2);
    apply_span(entry.highlight_start_3, entry.highlight_length_3);
}

[[nodiscard]] std::wstring QueryCurrentProcessUserSidString() {
    HANDLE hToken = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &hToken) || hToken == nullptr) {
        return {};
    }
    DWORD req_bytes = 0;
    (void)::GetTokenInformation(hToken, TokenUser, nullptr, 0, &req_bytes);
    std::wstring result;
    if (req_bytes > 0 && req_bytes <= 4096) {
        std::vector<uint8_t> buf(req_bytes, 0);
        if (::GetTokenInformation(hToken, TokenUser, buf.data(), req_bytes, &req_bytes)) {
            const auto* token_user = reinterpret_cast<const TOKEN_USER*>(buf.data());
            LPWSTR raw_sid = nullptr;
            if (token_user->User.Sid != nullptr &&
                ::ConvertSidToStringSidW(token_user->User.Sid, &raw_sid) &&
                raw_sid != nullptr) {
                result = raw_sid;
                ::LocalFree(raw_sid);
            }
        }
    }
    ::CloseHandle(hToken);
    return result;
}

[[nodiscard]] bool IsFolderOwnedByTrustedInstaller(const std::wstring& physical_folder) {
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(physical_folder);
    PSID owner_sid = nullptr;
    PSECURITY_DESCRIPTOR p_sd = nullptr;
    const DWORD err = ::GetNamedSecurityInfoW(
        ext_path.c_str(),
        SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION,
        &owner_sid,
        nullptr,
        nullptr,
        nullptr,
        &p_sd);
    if (err != ERROR_SUCCESS || owner_sid == nullptr) {
        if (p_sd != nullptr) {
            ::LocalFree(p_sd);
        }
        return false;
    }

    // Well-known SID for NT SERVICE\TrustedInstaller
    PSID ti_sid = nullptr;
    bool is_ti = false;
    if (::ConvertStringSidToSidW(
            L"S-1-5-80-956008885-3418522649-1831038044-185329263-1227672826",
            &ti_sid) &&
        ti_sid != nullptr) {
        is_ti = (::EqualSid(owner_sid, ti_sid) != FALSE);
        ::LocalFree(ti_sid);
    }
    if (p_sd != nullptr) {
        ::LocalFree(p_sd);
    }
    return is_ti;
}

[[nodiscard]] bool IsNonRenamableEntry(const DirectoryEntry& entry) noexcept {
    return entry.raw_name.empty() ||
           entry.full_path.empty() ||
           entry.full_path.starts_with(L"shell:") ||
           entry.full_path.starts_with(L"::{") ||
           entry.kind == shell_view::ShellItemKind::VirtualThisPc ||
           entry.kind == shell_view::ShellItemKind::VirtualRecycleBin ||
           entry.kind == shell_view::ShellItemKind::VirtualUserFolder ||
           entry.kind == shell_view::ShellItemKind::VirtualNetwork;
}

[[nodiscard]] std::wstring ExtractLowercaseExtensionWithDot(
    std::wstring_view raw_name,
    bool is_directory) {
    if (is_directory) {
        return {};
    }
    const size_t dot_pos = raw_name.find_last_of(L'.');
    if (dot_pos == std::wstring_view::npos || dot_pos == 0) {
        return {};
    }
    std::wstring ext(raw_name.substr(dot_pos));
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return ext;
}

[[nodiscard]] bool IsExecutableExtLower(std::wstring_view lower_ext) noexcept {
    return lower_ext == L".exe" || lower_ext == L".bat" ||
           lower_ext == L".cmd" || lower_ext == L".msi";
}

} // namespace

class FileListViewport::FileListInnerViewport final : public ui::VirtualizedViewport {
public:
    explicit FileListInnerViewport(FileListViewport* owner) noexcept
        : owner_(owner) {}

    void OnFocusGained() override {
        if (owner_ != nullptr) {
            owner_->last_focus_gain_msg_time_ = ::GetMessageTime();
        }
    }

    void OnFocusLost() override {
        if (owner_ != nullptr) {
            owner_->CancelSlowRenameTimer();
        }
    }

    bool ShouldAllowItemHoverAtViewportPoint(PointF local_pt_dip) const noexcept override {
        return !(owner_ != nullptr && owner_->IsPointInDetailsRightBlankZone(local_pt_dip));
    }

    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override {
        return (owner_ != nullptr) ? owner_->GetTooltipTextAtViewportPoint(local_pos_dip) : std::wstring{};
    }

    void OnMouseMove(ui::MouseEvent& event) override {
        ui::VirtualizedViewport::OnMouseMove(event);
        if (owner_ != nullptr) {
            owner_->UpdateHoveredItemCheckbox(event.local_pos_dip);
            if (GetMarqueeBox().IsActive()) {
                owner_->CancelSlowRenameTimer();
            }
        }
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        if (owner_ != nullptr && owner_->hovered_checkbox_index_.has_value()) {
            const auto prev_cb = owner_->hovered_checkbox_index_;
            owner_->hovered_checkbox_index_.reset();
            owner_->InvalidateViewportItemPair(prev_cb, std::nullopt);
        }
        ui::VirtualizedViewport::OnMouseLeave(event);
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (owner_ != nullptr) {
            owner_->CancelSlowRenameTimer();
            const uint64_t now_tick = ::GetTickCount64();
            owner_->last_mouse_down_tick_ms_ = now_tick;

            if (event.button == ui::MouseButton::Left &&
                event.local_pos_dip.y >= GetHeaderHeight() &&
                !owner_->IsPointInDetailsRightBlankZone(event.local_pos_dip)) {
                if (const auto cb_idx = owner_->HitTestItemCheckboxAtViewportPoint(event.local_pos_dip);
                    cb_idx.has_value()) {
                    owner_->HandleItemCheckboxClick(*cb_idx, event);
                    event.handled = true;
                    return;
                }
                const auto hit_idx = HitTestItemAtViewportLocalPoint(event.local_pos_dip);
                if (hit_idx.has_value() &&
                    owner_->snapshot_ &&
                    *hit_idx < owner_->snapshot_->GetVisibleCount()) {
                    const DirectoryEntry& entry = owner_->snapshot_->GetSortedEntry(*hit_idx);
                    if (owner_->selected_id_hashes_.size() == 1 &&
                        owner_->selected_id_hashes_.contains(entry.id_hash)) {
                        if (!IsNonRenamableEntry(entry) &&
                            owner_->CanArmSlowRenameOnMouseDown(event, entry.id_hash, now_tick) &&
                            owner_->IsPointOnEntryLabel(*hit_idx, event.local_pos_dip)) {
                            owner_->pending_slow_rename_hash_ = entry.id_hash;
                            owner_->pending_slow_rename_down_tick_ms_ = now_tick;
                        }
                        if (event.click_count == 1 &&
                            !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
                            !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) &&
                            !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
                            owner_->last_selected_click_hash_ = entry.id_hash;
                            owner_->last_selected_click_down_tick_ms_ = now_tick;
                        }
                    }
                }
            }
        }

        if (owner_ != nullptr &&
            event.local_pos_dip.y >= GetHeaderHeight() &&
            owner_->IsPointInDetailsRightBlankZone(event.local_pos_dip)) {
            SetHoveredItemIndex(std::nullopt);
            if (event.button == ui::MouseButton::Right) {
                owner_->HandleBlankAreaContextMenu(event);
                event.handled = true;
                return;
            }
            if (event.button == ui::MouseButton::Middle) {
                event.handled = true;
                return;
            }
            if (event.button == ui::MouseButton::Left) {
                ui::MouseEvent blank_ev = event;
                blank_ev.local_pos_dip.y =
                    GetHeaderHeight() + GetViewportContentLocalRect().Height() + GetTotalDocumentHeight() + 1024.0f;
                ui::VirtualizedViewport::OnMouseDown(blank_ev);
                GetMarqueeBox().ArmAtDocumentPoint(
                    ViewportLocalToDocument(event.local_pos_dip),
                    event.modifiers,
                    false);
                UpdateExternalDragPointer(event.local_pos_dip);
                StopEdgeAutoScroll();
                event.handled = true;
                return;
            }
        }
        ui::VirtualizedViewport::OnMouseDown(event);
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (owner_ != nullptr &&
            event.button == ui::MouseButton::Left &&
            !GetMarqueeBox().IsActive() &&
            owner_->IsPointInDetailsRightBlankZone(event.local_pos_dip)) {
            owner_->pending_slow_rename_hash_ = 0;
            owner_->pending_slow_rename_down_tick_ms_ = 0;
            ui::MouseEvent blank_ev = event;
            blank_ev.local_pos_dip.y =
                GetHeaderHeight() + GetViewportContentLocalRect().Height() + GetTotalDocumentHeight() + 1024.0f;
            ui::VirtualizedViewport::OnMouseUp(blank_ev);
            event.handled = blank_ev.handled;
            return;
        }
        ui::VirtualizedViewport::OnMouseUp(event);
        if (owner_ != nullptr) {
            owner_->pending_slow_rename_hash_ = 0;
            owner_->pending_slow_rename_down_tick_ms_ = 0;
        }
    }

    void OnMouseDoubleClick(ui::MouseEvent& event) override {
        if (owner_ != nullptr) {
            owner_->CancelSlowRenameTimer();
        }
        if (owner_ != nullptr &&
            event.local_pos_dip.y >= GetHeaderHeight() &&
            owner_->IsPointInDetailsRightBlankZone(event.local_pos_dip)) {
            event.handled = true;
            return;
        }
        if (owner_ != nullptr &&
            event.button == ui::MouseButton::Left &&
            event.local_pos_dip.y >= GetHeaderHeight()) {
            if (const auto cb_idx = owner_->HitTestItemCheckboxAtViewportPoint(event.local_pos_dip);
                cb_idx.has_value()) {
                owner_->HandleItemCheckboxClick(*cb_idx, event);
                event.handled = true;
                return;
            }
        }
        ui::VirtualizedViewport::OnMouseDoubleClick(event);
    }

    void OnMouseWheel(ui::MouseEvent& event) override {
        if (owner_ != nullptr) {
            owner_->CancelSlowRenameTimer();
            if (!event.is_horizontal_wheel &&
                !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
                !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) &&
                owner_->IsInlineRenaming() &&
                GetMaxScrollOffsetY() > 0.5f) {
                owner_->CommitInlineRenameIfActive();
                if (owner_->IsInlineRenaming()) {
                    event.handled = true;
                    return;
                }
            }
        }
        ui::VirtualizedViewport::OnMouseWheel(event);
    }

    void OnMouseCaptureLost() override {
        if (owner_ != nullptr) {
            owner_->CancelSlowRenameTimer();
        }
        ui::VirtualizedViewport::OnMouseCaptureLost();
    }

private:
    FileListViewport* owner_ = nullptr;
};

FileListViewport::FileListViewport()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)) {
    SetId("filemgr.file_list_viewport");
    SetClipToBounds(true);
    SetFocusable(true);

    viewport_ = std::make_shared<FileListInnerViewport>(this);
    viewport_->SetFocusable(false);
    viewport_->SetHeaderHeight(kDetailsHeaderHeightDip);
    viewport_->SetListRowHeight(kDetailsRowHeightDip, 0.0f);
    if (auto* v_sb = viewport_->GetVerticalScrollBar()) {
        v_sb->SetOnScrollOffsetChanged([this, v_sb](float new_offset) {
            CancelSlowRenameTimer();
            CommitInlineRenameIfActive();
            if (IsInlineRenaming()) {
                if (viewport_) {
                    v_sb->SetScrollOffset(viewport_->GetScrollOffsetY());
                }
                return;
            }
            if (viewport_) {
                viewport_->ScrollToOffset(new_offset, false);
            }
        });
    }

    viewport_->SetItemPaintCallback(
        [this](const ui::PaintContext& ctx, size_t idx, const RectF& rc, ui::WidgetStateFlags st) {
            PaintListOrGridItem(ctx, idx, rc, st);
        });

    viewport_->SetItemStateQueryCallback([this](size_t idx) -> ui::WidgetStateFlags {
        ui::WidgetStateFlags flags = ui::WidgetStateFlags::None;
        if (!snapshot_ || idx >= snapshot_->GetVisibleCount()) {
            return flags;
        }
        const DirectoryEntry& entry = snapshot_->GetSortedEntry(idx);
        if (selected_id_hashes_.contains(entry.id_hash)) {
            flags = flags | ui::WidgetStateFlags::Selected;
        }
        if (focused_display_index_.has_value() && *focused_display_index_ == idx &&
            IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
            flags = flags | ui::WidgetStateFlags::Focused;
        }
        if (drop_highlighted_index_.has_value() && *drop_highlighted_index_ == idx) {
            flags = flags | ui::WidgetStateFlags::Hovered | ui::WidgetStateFlags::Selected;
        }
        if (entry.is_hidden ||
            (file_op_engine_ != nullptr && file_op_engine_->IsPathHashInCutGhostState(entry.id_hash))) {
            flags = flags | ui::WidgetStateFlags::CutGhost;
        }
        return flags;
    });

    viewport_->SetItemDragHitTestCallback([this](size_t idx, PointF local_item_pos) -> bool {
        return ShouldStartOleDragOnItem(idx, local_item_pos);
    });

    viewport_->SetItemClickCallback([this](size_t idx, const ui::MouseEvent& ev) {
        HandleItemClick(idx, ev);
    });

    viewport_->SetItemDoubleClickCallback([this](size_t idx, const ui::MouseEvent& ev) {
        HandleItemDoubleClick(idx, ev);
    });

    viewport_->SetItemContextMenuCallback(
        [this](std::optional<size_t> idx, const ui::MouseEvent& ev) {
            HandleItemContextMenu(idx, ev);
        });

    viewport_->SetOleDragStartCallback([this](size_t anchor_idx, const ui::MouseEvent&) {
        StartOutboundOleDrag(anchor_idx);
    });

    viewport_->SetMarqueeSelectionCallback(
        [this](const RectF& doc_rect, ui::MarqueeCombineMode mode) {
            HandleMarqueeSelection(doc_rect, mode);
        });

    viewport_->SetOnSmoothScrollSettled([this]() {
        if (deferred_icon_fetch_during_scroll_) {
            deferred_icon_fetch_during_scroll_ = false;
            Invalidate();
        }
    });

    viewport_->SetOnScrollTargetChanged([this](float target_offset_y_dip, float direction_sign) {
        if (!suppress_scroll_prefetch_) {
            PrefetchIconsForScrollTarget(target_offset_y_dip, direction_sign);
        }
    });

    h_scrollbar_ = std::make_shared<ui::ScrollBarControl>(ui::ScrollOrientation::Horizontal);
    h_scrollbar_->SetDelegateWheelToParent(true);
    h_scrollbar_->SetVisible(false);
    h_scrollbar_->SetOnScrollOffsetChanged([this](float new_x) {
        CancelSlowRenameTimer();
        CommitInlineRenameIfActive();
        if (IsInlineRenaming()) {
            if (h_scrollbar_) {
                h_scrollbar_->SetScrollOffset(horizontal_scroll_dip_);
            }
            return;
        }
        horizontal_scroll_dip_ = new_x;
        h_smooth_scroll_.Cancel(GetHost(), horizontal_scroll_dip_);
        Invalidate();
    });

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    btn_request_admin_ = std::make_shared<ui::ButtonControl>(
        is_en ? L"Request Administrator Access" : ZhUiC(L"获取管理员权限"),
        ui::ButtonVisualStyle::Accent);
    btn_request_admin_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn_request_admin_->SetIconGlyph(FluentIconGlyph::ShieldAdmin, 16.0f);
    btn_request_admin_->SetCornerRadius(6.0f);
    btn_request_admin_->SetVisible(false);
    btn_request_admin_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (snapshot_ && snapshot_->status == EnumerationStatus::NetworkAuthRequired) {
            if (on_refresh_requested_) {
                on_refresh_requested_();
            }
            return;
        }
        RequestRestrictedFolderAccessAsync();
    });

    AddChild(viewport_);
    AddChild(h_scrollbar_);
    AddChild(btn_request_admin_);
    if (auto edit_widget = rename_controller_.GetEditBoxWidget()) {
        AddChild(edit_widget);
    }
}

FileListViewport::~FileListViewport() {
    Shutdown();
}

void FileListViewport::Initialize(
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    FileManagerStateStore* state_store,
    shell_view::IconExtractionPipeline* icon_pipeline,
    shell_view::FileOperationEngine* file_op_engine,
    shell_view::NativeContextMenuHost* context_menu_host,
    shell_view::PinnedItemsManager* pinned_mgr,
    shell_view::DesktopNamespaceModel* desktop_model,
    core::BrushAndFontCache* brush_cache) {
    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    state_store_ = state_store;
    icon_pipeline_ = icon_pipeline;
    file_op_engine_ = file_op_engine;
    context_menu_host_ = context_menu_host;
    pinned_mgr_ = pinned_mgr;
    desktop_model_ = desktop_model;
    if (brush_cache != nullptr) {
        brush_cache_ = brush_cache;
    }
    if (!alive_token_ || !alive_token_->load(std::memory_order_acquire)) {
        alive_token_ = std::make_shared<std::atomic<bool>>(true);
    }

    if (state_store_ != nullptr) {
        columns_ = state_store_->GetColumnsState();
        view_mode_ = state_store_->GetLayoutState().view_mode;
    }

    show_item_checkboxes_ =
        (config_center_ != nullptr) ? config_center_->GetConfig().file_manager.show_item_checkboxes : false;
    is_tablet_posture_ = ime_compat::IsTabletPosture();

    item_checkboxes_sub_ = {};
    tablet_posture_sub_ = {};
    if (event_bus_ != nullptr) {
        auto alive = alive_token_;
        item_checkboxes_sub_ = event_bus_->SubscribeScoped<events::ItemCheckboxesChangedEvent>(
            [this, alive](const events::ItemCheckboxesChangedEvent& evt) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (show_item_checkboxes_ != evt.showItemCheckboxes) {
                    show_item_checkboxes_ = evt.showItemCheckboxes;
                    hovered_header_checkbox_ = false;
                    hovered_checkbox_index_.reset();
                    Invalidate();
                }
            });
        tablet_posture_sub_ = event_bus_->SubscribeScoped<events::TabletPostureChangedEvent>(
            [this, alive](const events::TabletPostureChangedEvent& evt) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (is_tablet_posture_ != evt.isTabletPosture) {
                    is_tablet_posture_ = evt.isTabletPosture;
                    if (show_item_checkboxes_) {
                        Invalidate();
                    }
                }
            });
    }

    rename_controller_.BindServices(file_op_engine_, config_center_, event_bus_, nullptr);
    rename_controller_.SetAdjacentTargetResolver(
        [this, alive = alive_token_](const std::wstring& current_path, int32_t delta)
            -> std::optional<shell_view::InlineRenameTarget> {
            if (suppress_next_tab_rename_advance_) {
                suppress_next_tab_rename_advance_ = false;
                return std::nullopt;
            }
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return std::nullopt;
            }
            if (!snapshot_ || snapshot_->GetVisibleCount() == 0) {
                return std::nullopt;
            }
            const uint64_t cur_hash = HashNormalizedPathFnv1a64(current_path);
            std::optional<size_t> cur_idx;
            for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
                if (snapshot_->GetSortedEntry(i).id_hash == cur_hash) {
                    cur_idx = i;
                    break;
                }
            }
            if (!cur_idx.has_value()) {
                return std::nullopt;
            }
            int64_t next_signed = static_cast<int64_t>(*cur_idx) + delta;
            while (next_signed >= 0 &&
                   next_signed < static_cast<int64_t>(snapshot_->GetVisibleCount())) {
                const DirectoryEntry& cand =
                    snapshot_->GetSortedEntry(static_cast<size_t>(next_signed));
                if (!cand.full_path.starts_with(L"shell:") &&
                    !cand.full_path.starts_with(L"::{")) {
                    break;
                }
                next_signed += (delta >= 0) ? 1 : -1;
            }
            if (next_signed < 0 ||
                next_signed >= static_cast<int64_t>(snapshot_->GetVisibleCount())) {
                return std::nullopt;
            }
            const size_t next_idx = static_cast<size_t>(next_signed);
            pending_batch_rename_paths_.clear();
            focused_display_index_ = next_idx;
            selection_anchor_index_ = next_idx;
            selected_id_hashes_.clear();
            const DirectoryEntry& next_entry = snapshot_->GetSortedEntry(next_idx);
            selected_id_hashes_.insert(next_entry.id_hash);
            viewport_->EnsureItemVisible(next_idx, false);
            NotifySelectionChanged();

            const std::wstring next_full(next_entry.full_path);
            if (on_before_file_mutation_) {
                on_before_file_mutation_(std::span<const std::wstring>(&next_full, 1));
            }

            if (view_mode_ == FileExplorerViewMode::Details && horizontal_scroll_dip_ > 0.5f) {
                horizontal_scroll_dip_ = 0.0f;
                h_smooth_scroll_.Cancel(GetHost(), 0.0f);
                if (h_scrollbar_) {
                    h_scrollbar_->SetScrollOffset(0.0f);
                }
            }

            shell_view::InlineRenameTarget target{};
            target.full_path_or_id = next_full;
            target.raw_file_name = std::wstring(next_entry.raw_name);
            target.edit_bounds_dip = ComputeInlineRenameEditBoundsLocal(next_idx);
            target.is_directory = next_entry.is_directory;
            if (view_mode_ != FileExplorerViewMode::Details) {
                const float vp_bottom =
                    viewport_ ? viewport_->GetBounds().bottom : GetLocalBounds().bottom;
                const float avail_h = vp_bottom - target.edit_bounds_dip.top - 4.0f;
                target.max_edit_height_dip = std::clamp(avail_h, 22.0f, 118.0f);
                target.multiline_icon_mode = true;
            }
            return target;
        });

    rename_controller_.SetOnCommitRename(
        [this, alive = alive_token_](
            const shell_view::InlineRenameTarget& target,
            const std::wstring& new_raw_name) -> bool {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return false;
            }
            last_rename_end_msg_time_ = ::GetMessageTime();
            CancelSlowRenameTimer();

            std::vector<std::wstring> batch_paths = std::move(pending_batch_rename_paths_);
            pending_batch_rename_paths_.clear();
            const bool is_multi_batch =
                batch_paths.size() > 1 &&
                !target.is_pinned_item_only &&
                !target.full_path_or_id.empty() &&
                !shell_view::PortableDeviceManager::IsPortableDevicePath(target.full_path_or_id) &&
                shell_view::ArePathsEqualCaseAware(batch_paths.front(), target.full_path_or_id);

            // Ensure IPreviewHandler::Unload() releases file lock before rename!
            if (on_before_file_mutation_) {
                if (is_multi_batch) {
                    on_before_file_mutation_(batch_paths);
                } else if (!target.full_path_or_id.empty()) {
                    on_before_file_mutation_(
                        std::span<const std::wstring>(&target.full_path_or_id, 1));
                }
            }
            if (target.is_pinned_item_only || target.full_path_or_id.empty()) {
                return false;
            }

            if (is_multi_batch) {
                if (file_op_engine_ == nullptr) {
                    return false;
                }
                suppress_next_tab_rename_advance_ = true;
                HWND parent_hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
                file_op_engine_->RenameItemsBatchAsync(
                    std::move(batch_paths),
                    target.raw_file_name,
                    target.is_directory,
                    new_raw_name,
                    parent_hwnd,
                    [this, alive](const Result<shell_view::FileOperationOutcome>& res) {
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        if (!res.IsOk() || res.Value().renamed_pairs.empty()) {
                            return;
                        }
                        ApplyPostBatchRenameSnapshotUpdate(res.Value().renamed_pairs);
                    });
                return true;
            }

            if (shell_view::PortableDeviceManager::IsPortableDevicePath(target.full_path_or_id)) {
                auto ev_bus = event_bus_;
                auto rename_task = [this, alive, ev_bus, old_path = target.full_path_or_id, new_raw_name]() {
                    const auto res = shell_view::PortableDeviceManager::RenameObject(old_path, new_raw_name);
                    if (!res.succeeded || !alive || !alive->load(std::memory_order_acquire)) {
                        return;
                    }
                    const std::wstring resolved = res.created_or_renamed_path;
                    auto post_fn = [this, alive, old_path, resolved, new_raw_name]() {
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        ApplyPostRenameSnapshotUpdate(old_path, resolved, new_raw_name);
                        if (on_refresh_requested_) {
                            on_refresh_requested_();
                        }
                    };
                    if (ev_bus != nullptr) {
                        ev_bus->PostCallbackToMainThread(std::move(post_fn));
                    }
                };
                if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
                    thread_pool_->SubmitMta(std::move(rename_task));
                } else {
                    std::thread(std::move(rename_task)).detach();
                }
                return true;
            }

            if (file_op_engine_ == nullptr) {
                return false;
            }

            HWND parent_hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
            file_op_engine_->RenameItemAsync(
                target.full_path_or_id,
                new_raw_name,
                parent_hwnd,
                [this, alive, old_path = target.full_path_or_id, new_raw_name](
                    const Result<shell_view::FileOperationOutcome>& res) {
                    if (!alive || !alive->load(std::memory_order_acquire)) {
                        return;
                    }
                    if (!res.IsOk() || !res.Value().succeeded) {
                        return;
                    }
                    std::wstring resolved_new_path;
                    if (!res.Value().created_or_affected_paths.empty()) {
                        resolved_new_path = res.Value().created_or_affected_paths.front();
                    } else {
                        const std::wstring clean_old =
                            os::FileSystemUtils::StripExtendedLengthPrefix(old_path);
                        resolved_new_path =
                            (std::filesystem::path(clean_old).parent_path() / new_raw_name)
                                .wstring();
                    }
                    ApplyPostRenameSnapshotUpdate(old_path, resolved_new_path, new_raw_name);
                });
            return true;
        });

    SyncViewportModeAndMetrics();
}

void FileListViewport::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    if (icon_cancel_gen_) {
        icon_cancel_gen_->fetch_add(1, std::memory_order_acq_rel);
    }
    icon_key_cache_.clear();
    frame_grid_label_format_ = nullptr;
    CancelSlowRenameTimer();
    item_checkboxes_sub_ = {};
    tablet_posture_sub_ = {};
    icon_repaint_queued_ = false;
    marquee_base_captured_ = false;
    marquee_base_selected_hashes_.clear();
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
    }
    rename_controller_.CancelRename();
    pending_batch_rename_paths_.clear();
    suppress_next_tab_rename_advance_ = false;
    snapshot_.reset();
    on_navigate_folder_ = nullptr;
    on_selection_summary_ = nullptr;
    on_sort_changed_ = nullptr;
    on_view_mode_changed_ = nullptr;
    on_refresh_requested_ = nullptr;
    on_before_file_mutation_ = nullptr;
    on_outbound_drag_completed_ = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_viewport_aux_mutex);
        g_viewport_aux_map.erase(this);
    }
}

void FileListViewport::OnFocusGained() {
    last_focus_gain_msg_time_ = ::GetMessageTime();
    if (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() &&
        snapshot_ && snapshot_->GetVisibleCount() > 0 && !focused_display_index_.has_value()) {
        focused_display_index_ = 0;
        if (viewport_) {
            viewport_->EnsureItemVisible(0, false);
        }
    }
    Invalidate();
}

void FileListViewport::OnFocusLost() {
    CancelSlowRenameTimer();
    type_ahead_buf_.clear();
    Invalidate();
}

void FileListViewport::OnInlineRenameFinishedFromKeyboard() {
    last_rename_end_msg_time_ = ::GetMessageTime();
    CancelSlowRenameTimer();
    RequestFocus(true);
}

bool FileListViewport::IsFocusedItemSelected() const noexcept {
    if (!snapshot_ || !focused_display_index_.has_value() ||
        *focused_display_index_ >= snapshot_->GetVisibleCount()) {
        return false;
    }
    return selected_id_hashes_.contains(snapshot_->GetSortedEntry(*focused_display_index_).id_hash);
}

void FileListViewport::CancelSlowRenameTimer() noexcept {
    if (slow_rename_timer_running_) {
        slow_rename_timer_running_ = false;
        HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
        if (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) {
            ::KillTimer(hwnd, kSlowRenameTimerId);
        }
    }
    pending_slow_rename_hash_ = 0;
    pending_slow_rename_down_tick_ms_ = 0;
    armed_slow_rename_hash_ = 0;
}

bool FileListViewport::IsPointOnEntryLabel(
    size_t display_index,
    PointF viewport_local_pos_dip) const {
    if (!snapshot_ || !viewport_ || display_index >= snapshot_->GetVisibleCount()) {
        return false;
    }

    const DirectoryEntry& entry = snapshot_->GetSortedEntry(display_index);
    if (entry.display_name.empty()) {
        return false;
    }

    const RectF item_rc = viewport_->GetItemViewportLocalRect(display_index);
    if (item_rc.IsEmpty()) {
        return false;
    }

    if (view_mode_ == FileExplorerViewMode::Details) {
        if (viewport_local_pos_dip.y < item_rc.top || viewport_local_pos_dip.y > item_rc.bottom) {
            return false;
        }

        const float col_x = item_rc.left - horizontal_scroll_dip_;
        const float hit_left = col_x + GetDetailsTextLeftOffsetDip() - 2.0f;
        const float hit_right = col_x + columns_.col_name_width_dip - 2.0f;
        return hit_right > hit_left &&
               viewport_local_pos_dip.x >= hit_left &&
               viewport_local_pos_dip.x <= hit_right;
    }

    // Grid modes (SmallIcons / MediumIcons / LargeIcons / ExtraLargeIcons)
    const float icon_sz = shell_view::GetIconTierBaseDip(MapViewModeToIconTier(view_mode_));
    const float label_top = item_rc.top + 6.0f + icon_sz + 4.0f;
    const float hit_top = label_top - 2.0f;
    if (viewport_local_pos_dip.y < hit_top || viewport_local_pos_dip.y > item_rc.bottom) {
        return false;
    }

    constexpr float kSidePadding = 4.0f;
    const float text_max_w = (std::max)(16.0f, item_rc.Width() - kSidePadding * 2.0f);
    const float text_origin_x = item_rc.left + kSidePadding;

    float hit_left = text_origin_x;
    float hit_right = text_origin_x + text_max_w;
    float hit_bottom = item_rc.bottom;

    if (brush_cache_ != nullptr) {
        auto* fmt = brush_cache_->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            12.0f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            DWRITE_WORD_WRAPPING_WRAP);
        if (fmt != nullptr) {
            if (auto layout = brush_cache_->CreateTextLayout(
                    entry.display_name,
                    fmt,
                    text_max_w,
                    160.0f,
                    false)) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    const float center_x = text_origin_x + tm.left + tm.width * 0.5f;
                    const float half_w = (std::max)(10.0f, tm.width * 0.5f + 4.0f);
                    hit_left = (std::max)(item_rc.left + 2.0f, center_x - half_w);
                    hit_right = (std::min)(item_rc.right - 2.0f, center_x + half_w);
                    hit_bottom = (std::min)(
                        item_rc.bottom,
                        label_top + (std::max)(16.5f, std::ceil(tm.height)) + 3.0f);
                }
            }
        }
    }

    return viewport_local_pos_dip.x >= hit_left &&
           viewport_local_pos_dip.x <= hit_right &&
           viewport_local_pos_dip.y >= hit_top &&
           viewport_local_pos_dip.y <= hit_bottom;
}

bool FileListViewport::CanArmSlowRenameOnMouseDown(
    const ui::MouseEvent& event,
    uint64_t hit_hash,
    uint64_t now_tick_ms) const noexcept {
    if (event.button != ui::MouseButton::Left || event.click_count != 1) {
        return false;
    }
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        return false;
    }
    if (!IsFocused() || rename_controller_.IsRenaming()) {
        return false;
    }
    const LONG msg_time = ::GetMessageTime();
    if (last_focus_gain_msg_time_.has_value() && msg_time == *last_focus_gain_msg_time_) {
        return false;
    }
    if (last_rename_end_msg_time_.has_value() && msg_time == *last_rename_end_msg_time_) {
        return false;
    }
    const uint64_t dbl_ms = static_cast<uint64_t>(std::clamp(::GetDoubleClickTime(), 100u, 5000u));
    if (last_selected_click_hash_ == hit_hash &&
        last_selected_click_down_tick_ms_ != 0 &&
        now_tick_ms >= last_selected_click_down_tick_ms_ &&
        (now_tick_ms - last_selected_click_down_tick_ms_) < dbl_ms) {
        return false;
    }
    return true;
}

void FileListViewport::HandleSlowRenameTimer() {
    const uint64_t target_hash = armed_slow_rename_hash_;
    const float armed_scroll_y = armed_slow_rename_scroll_y_dip_;
    const float armed_scroll_x = armed_slow_rename_scroll_x_dip_;
    CancelSlowRenameTimer();

    if (target_hash == 0 || !IsEffectivelyVisible() || !IsFocused() ||
        rename_controller_.IsRenaming() || !snapshot_ || !viewport_) {
        return;
    }
    HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
    if (hwnd == nullptr || ::IsWindow(hwnd) == FALSE || ::GetForegroundWindow() != hwnd) {
        return;
    }
    if (ui::PopupMenuWindow::Shared().IsMenuOpen()) {
        return;
    }
    if (std::abs(viewport_->GetScrollOffsetY() - armed_scroll_y) >= 0.5f ||
        std::abs(horizontal_scroll_dip_ - armed_scroll_x) >= 0.5f) {
        return;
    }
    if (selected_id_hashes_.size() != 1 || !selected_id_hashes_.contains(target_hash)) {
        return;
    }

    for (size_t idx = 0; idx < snapshot_->GetVisibleCount(); ++idx) {
        const DirectoryEntry& entry = snapshot_->GetSortedEntry(idx);
        if (entry.id_hash == target_hash) {
            if (!IsNonRenamableEntry(entry)) {
                focused_display_index_ = idx;
                selection_anchor_index_ = idx;
                (void)BeginInlineRenameFocusedItem();
            }
            break;
        }
    }
}

void FileListViewport::ApplyPostRenameSnapshotUpdate(
    const std::wstring& old_path,
    const std::wstring& new_full_path,
    const std::wstring& fallback_new_raw_name) {
    const std::wstring clean_old_path = os::FileSystemUtils::StripExtendedLengthPrefix(old_path);
    const std::wstring clean_new_path = os::FileSystemUtils::StripExtendedLengthPrefix(new_full_path);
    if (clean_old_path.empty() || clean_new_path.empty()) {
        return;
    }

    const uint64_t old_hash = HashNormalizedPathFnv1a64(clean_old_path);
    const uint64_t new_hash = HashNormalizedPathFnv1a64(clean_new_path);

    if (!snapshot_) {
        if (selected_id_hashes_.erase(old_hash) > 0) {
            selected_id_hashes_.insert(new_hash);
        }
        return;
    }

    std::optional<size_t> matched_entry_idx;
    for (size_t i = 0; i < snapshot_->entries.size(); ++i) {
        if (snapshot_->entries[i].id_hash == old_hash) {
            matched_entry_idx = i;
            break;
        }
    }
    if (!matched_entry_idx.has_value()) {
        if (selected_id_hashes_.erase(old_hash) > 0) {
            selected_id_hashes_.insert(new_hash);
        }
        return;
    }

    auto next_snap = std::make_shared<DirectorySnapshot>();
    next_snap->generation_id = snapshot_->generation_id + 1;
    next_snap->folder_path = snapshot_->folder_path;
    next_snap->status = snapshot_->status;
    next_snap->win32_error_code = snapshot_->win32_error_code;
    next_snap->is_partial_progressive = snapshot_->is_partial_progressive;
    next_snap->is_search_result = snapshot_->is_search_result;
    next_snap->is_downloads_root = snapshot_->is_downloads_root;
    next_snap->is_zip_archive_view = snapshot_->is_zip_archive_view;
    next_snap->is_portable_device_view = snapshot_->is_portable_device_view;
    next_snap->is_portable_device_root = snapshot_->is_portable_device_root;
    next_snap->is_read_only_volume = snapshot_->is_read_only_volume;
    next_snap->is_cloud_sync_scope = snapshot_->is_cloud_sync_scope;
    next_snap->cloud_sync_provider_name = snapshot_->cloud_sync_provider_name;
    next_snap->is_incremental_watcher_update = true;
    next_snap->backing_arena_owner =
        (snapshot_->string_arena.GetTotalAllocatedChars() > 0 || !snapshot_->backing_arena_owner)
            ? snapshot_
            : snapshot_->backing_arena_owner;
    next_snap->entries = snapshot_->entries;
    next_snap->sorted_indices = snapshot_->sorted_indices;
    next_snap->sort_field = snapshot_->sort_field;
    next_snap->sort_ascending = snapshot_->sort_ascending;

    DirectoryEntry& updated = next_snap->entries[*matched_entry_idx];
    std::wstring actual_raw_name = std::filesystem::path(clean_new_path).filename().wstring();
    if (actual_raw_name.empty()) {
        actual_raw_name = fallback_new_raw_name;
    }

    const bool show_extensions =
        (config_center_ != nullptr) ? config_center_->GetConfig().file_manager.show_file_extensions : true;
    const std::wstring lower_ext =
        ExtractLowercaseExtensionWithDot(actual_raw_name, updated.is_directory);
    const std::wstring disp_name = shell_view::DesktopNamespaceModel::ComputeDisplayName(
        actual_raw_name, updated.is_directory, show_extensions);

    updated.id_hash = new_hash;
    updated.full_path = next_snap->string_arena.Allocate(clean_new_path);
    updated.raw_name = next_snap->string_arena.Allocate(actual_raw_name);
    updated.display_name = next_snap->string_arena.Allocate(disp_name);
    updated.extension = next_snap->string_arena.Allocate(lower_ext);
    updated.type_name =
        DirectoryEnumerator::GetCachedExtensionTypeName(lower_ext, updated.is_directory);
    updated.visual_name_weight =
        DirectoryEnumerator::ComputeVisualLengthWeight(updated.display_name);
    updated.highlight_start = 0;
    updated.highlight_length = 0;
    updated.is_archive = !updated.is_directory && DirectoryEnumerator::IsArchiveExtension(lower_ext);
    updated.is_shortcut = !updated.is_directory && (lower_ext == L".lnk" || lower_ext == L".url");
    updated.is_executable = !updated.is_directory && IsExecutableExtLower(lower_ext);

    // If a subfolder was renamed while displaying recursive search results, update descendant paths too
    if (updated.is_directory && next_snap->is_search_result) {
        std::wstring new_dir_base = clean_new_path;
        while (new_dir_base.size() > 3 && (new_dir_base.back() == L'\\' || new_dir_base.back() == L'/')) {
            new_dir_base.pop_back();
        }
        for (size_t i = 0; i < next_snap->entries.size(); ++i) {
            if (i == *matched_entry_idx) {
                continue;
            }
            DirectoryEntry& child = next_snap->entries[i];
            size_t matched_prefix_len = 0;
            if (shell_view::IsPathEqualOrDescendantCaseAware(
                    child.full_path, clean_old_path, &matched_prefix_len) &&
                matched_prefix_len < child.full_path.size()) {
                std::wstring_view rel_tail = child.full_path.substr(matched_prefix_len);
                while (!rel_tail.empty() && (rel_tail.front() == L'\\' || rel_tail.front() == L'/')) {
                    rel_tail.remove_prefix(1);
                }
                if (!rel_tail.empty()) {
                    const uint64_t prev_child_hash = child.id_hash;
                    std::wstring rebased_child = new_dir_base;
                    if (!rebased_child.empty() && rebased_child.back() != L'\\') {
                        rebased_child.push_back(L'\\');
                    }
                    rebased_child.append(rel_tail);
                    const uint64_t next_child_hash = HashNormalizedPathFnv1a64(rebased_child);
                    child.id_hash = next_child_hash;
                    child.full_path = next_snap->string_arena.Allocate(rebased_child);
                    if (selected_id_hashes_.erase(prev_child_hash) > 0) {
                        selected_id_hashes_.insert(next_child_hash);
                    }
                }
            }
        }
    }

    if (selected_id_hashes_.erase(old_hash) > 0 || selected_id_hashes_.empty()) {
        selected_id_hashes_.insert(new_hash);
    }

    BindSnapshot(std::move(next_snap), true, 0.0f, {}, clean_new_path, false);
}

void FileListViewport::ApplyPostBatchRenameSnapshotUpdate(
    const std::vector<std::pair<std::wstring, std::wstring>>& renamed_pairs) {
    if (renamed_pairs.empty()) {
        return;
    }
    if (renamed_pairs.size() == 1) {
        const auto& [old_p, new_p] = renamed_pairs.front();
        ApplyPostRenameSnapshotUpdate(
            old_p,
            new_p,
            std::filesystem::path(os::FileSystemUtils::StripExtendedLengthPrefix(new_p))
                .filename()
                .wstring());
        return;
    }

    struct CleanRenamePair {
        std::wstring clean_old;
        std::wstring clean_new;
        uint64_t old_hash = 0;
        uint64_t new_hash = 0;
    };

    std::vector<CleanRenamePair> pairs;
    pairs.reserve(renamed_pairs.size());
    std::unordered_map<uint64_t, size_t> old_hash_to_pair;
    old_hash_to_pair.reserve(renamed_pairs.size());

    for (const auto& [raw_old, raw_new] : renamed_pairs) {
        std::wstring clean_old = os::FileSystemUtils::StripExtendedLengthPrefix(raw_old);
        std::wstring clean_new = os::FileSystemUtils::StripExtendedLengthPrefix(raw_new);
        if (clean_old.empty() || clean_new.empty()) {
            continue;
        }
        const uint64_t old_h = HashNormalizedPathFnv1a64(clean_old);
        const uint64_t new_h = HashNormalizedPathFnv1a64(clean_new);
        old_hash_to_pair[old_h] = pairs.size();
        pairs.push_back(CleanRenamePair{std::move(clean_old), std::move(clean_new), old_h, new_h});
    }
    if (pairs.empty()) {
        return;
    }

    if (!snapshot_) {
        for (const auto& p : pairs) {
            if (selected_id_hashes_.erase(p.old_hash) > 0) {
                selected_id_hashes_.insert(p.new_hash);
            }
        }
        return;
    }

    auto next_snap = std::make_shared<DirectorySnapshot>();
    next_snap->generation_id = snapshot_->generation_id + 1;
    next_snap->folder_path = snapshot_->folder_path;
    next_snap->status = snapshot_->status;
    next_snap->win32_error_code = snapshot_->win32_error_code;
    next_snap->is_partial_progressive = snapshot_->is_partial_progressive;
    next_snap->is_search_result = snapshot_->is_search_result;
    next_snap->is_downloads_root = snapshot_->is_downloads_root;
    next_snap->is_zip_archive_view = snapshot_->is_zip_archive_view;
    next_snap->is_portable_device_view = snapshot_->is_portable_device_view;
    next_snap->is_portable_device_root = snapshot_->is_portable_device_root;
    next_snap->is_read_only_volume = snapshot_->is_read_only_volume;
    next_snap->is_cloud_sync_scope = snapshot_->is_cloud_sync_scope;
    next_snap->cloud_sync_provider_name = snapshot_->cloud_sync_provider_name;
    next_snap->is_incremental_watcher_update = true;
    next_snap->backing_arena_owner =
        (snapshot_->string_arena.GetTotalAllocatedChars() > 0 || !snapshot_->backing_arena_owner)
            ? snapshot_
            : snapshot_->backing_arena_owner;
    next_snap->entries = snapshot_->entries;
    next_snap->sorted_indices = snapshot_->sorted_indices;
    next_snap->sort_field = snapshot_->sort_field;
    next_snap->sort_ascending = snapshot_->sort_ascending;

    std::wstring focused_path = pairs.front().clean_new;
    if (focused_display_index_.has_value() &&
        *focused_display_index_ < snapshot_->GetVisibleCount()) {
        const DirectoryEntry& focused_entry = snapshot_->GetSortedEntry(*focused_display_index_);
        const auto focused_it = old_hash_to_pair.find(focused_entry.id_hash);
        if (focused_it != old_hash_to_pair.end()) {
            focused_path = pairs[focused_it->second].clean_new;
        } else if (!focused_entry.full_path.empty()) {
            focused_path.assign(focused_entry.full_path);
        }
    }

    const bool show_extensions =
        (config_center_ != nullptr) ? config_center_->GetConfig().file_manager.show_file_extensions : true;

    std::vector<std::pair<std::wstring, std::wstring>> renamed_dirs;
    bool any_matched = false;
    for (auto& entry : next_snap->entries) {
        const auto it = old_hash_to_pair.find(entry.id_hash);
        if (it == old_hash_to_pair.end()) {
            continue;
        }
        any_matched = true;
        const CleanRenamePair& p = pairs[it->second];
        const std::wstring actual_raw_name = std::filesystem::path(p.clean_new).filename().wstring();
        const std::wstring lower_ext =
            ExtractLowercaseExtensionWithDot(actual_raw_name, entry.is_directory);
        const std::wstring disp_name = shell_view::DesktopNamespaceModel::ComputeDisplayName(
            actual_raw_name, entry.is_directory, show_extensions);

        entry.id_hash = p.new_hash;
        entry.full_path = next_snap->string_arena.Allocate(p.clean_new);
        entry.raw_name = next_snap->string_arena.Allocate(actual_raw_name);
        entry.display_name = next_snap->string_arena.Allocate(disp_name);
        entry.extension = next_snap->string_arena.Allocate(lower_ext);
        entry.type_name =
            DirectoryEnumerator::GetCachedExtensionTypeName(lower_ext, entry.is_directory);
        entry.visual_name_weight =
            DirectoryEnumerator::ComputeVisualLengthWeight(entry.display_name);
        entry.highlight_start = 0;
        entry.highlight_length = 0;
        entry.is_archive = !entry.is_directory && DirectoryEnumerator::IsArchiveExtension(lower_ext);
        entry.is_shortcut = !entry.is_directory && (lower_ext == L".lnk" || lower_ext == L".url");
        entry.is_executable = !entry.is_directory && IsExecutableExtLower(lower_ext);

        if (entry.is_directory && next_snap->is_search_result) {
            renamed_dirs.emplace_back(p.clean_old, p.clean_new);
        }
    }

    if (!any_matched) {
        for (const auto& p : pairs) {
            if (selected_id_hashes_.erase(p.old_hash) > 0) {
                selected_id_hashes_.insert(p.new_hash);
            }
        }
        return;
    }

    for (const auto& p : pairs) {
        selected_id_hashes_.erase(p.old_hash);
    }
    for (const auto& p : pairs) {
        selected_id_hashes_.insert(p.new_hash);
    }

    if (!renamed_dirs.empty()) {
        // Deepest-first so nested renamed directories rebase children cleanly in one pass.
        std::stable_sort(
            renamed_dirs.begin(),
            renamed_dirs.end(),
            [](const auto& a, const auto& b) {
                return a.first.size() > b.first.size();
            });
        for (const auto& [old_dir, new_dir] : renamed_dirs) {
            std::wstring new_dir_base = new_dir;
            while (new_dir_base.size() > 3 &&
                   (new_dir_base.back() == L'\\' || new_dir_base.back() == L'/')) {
                new_dir_base.pop_back();
            }
            for (auto& child : next_snap->entries) {
                size_t matched_prefix_len = 0;
                if (shell_view::IsPathEqualOrDescendantCaseAware(
                        child.full_path, old_dir, &matched_prefix_len) &&
                    matched_prefix_len < child.full_path.size()) {
                    std::wstring_view rel_tail = child.full_path.substr(matched_prefix_len);
                    while (!rel_tail.empty() &&
                           (rel_tail.front() == L'\\' || rel_tail.front() == L'/')) {
                        rel_tail.remove_prefix(1);
                    }
                    if (!rel_tail.empty()) {
                        const uint64_t prev_child_hash = child.id_hash;
                        std::wstring rebased_child = new_dir_base;
                        if (!rebased_child.empty() && rebased_child.back() != L'\\') {
                            rebased_child.push_back(L'\\');
                        }
                        rebased_child.append(rel_tail);
                        const uint64_t next_child_hash = HashNormalizedPathFnv1a64(rebased_child);
                        child.id_hash = next_child_hash;
                        child.full_path = next_snap->string_arena.Allocate(rebased_child);
                        if (selected_id_hashes_.erase(prev_child_hash) > 0) {
                            selected_id_hashes_.insert(next_child_hash);
                        }
                    }
                }
            }
            size_t focused_prefix_len = 0;
            if (shell_view::IsPathEqualOrDescendantCaseAware(
                    focused_path, old_dir, &focused_prefix_len) &&
                focused_prefix_len < focused_path.size()) {
                std::wstring_view rel_tail(
                    focused_path.data() + focused_prefix_len,
                    focused_path.size() - focused_prefix_len);
                while (!rel_tail.empty() &&
                       (rel_tail.front() == L'\\' || rel_tail.front() == L'/')) {
                    rel_tail.remove_prefix(1);
                }
                if (!rel_tail.empty()) {
                    std::wstring rebased_focused = new_dir_base;
                    if (!rebased_focused.empty() && rebased_focused.back() != L'\\') {
                        rebased_focused.push_back(L'\\');
                    }
                    rebased_focused.append(rel_tail);
                    focused_path = std::move(rebased_focused);
                }
            }
        }
    }

    BindSnapshot(std::move(next_snap), true, 0.0f, {}, focused_path, false);
}

void FileListViewport::SetCustomOleDragHandler(CustomOleDragHandler cb) {
    std::lock_guard<std::mutex> lock(g_viewport_aux_mutex);
    g_viewport_aux_map[this].custom_ole_drag_cb = std::move(cb);
}

// ============================================================================
// Snapshot Binding & Viewport Anchor Preservation
// ============================================================================

void FileListViewport::BindSnapshot(
    std::shared_ptr<const DirectorySnapshot> snapshot,
    bool preserve_or_restore_anchor,
    float target_scroll_y_dip,
    std::span<const std::wstring> select_paths,
    std::wstring_view focused_path,
    bool center_selected_item) {
    const bool is_incremental = snapshot && snapshot->is_incremental_watcher_update;
    const float prev_scroll_y = viewport_ ? viewport_->GetScrollOffsetY() : 0.0f;

    uint64_t prev_focused_hash = 0;
    if (is_incremental && snapshot_ && focused_display_index_.has_value() &&
        *focused_display_index_ < snapshot_->GetVisibleCount()) {
        prev_focused_hash = snapshot_->GetSortedEntry(*focused_display_index_).id_hash;
    }

    if (!is_incremental) {
        CancelSlowRenameTimer();
        last_selected_click_hash_ = 0;
        last_selected_click_down_tick_ms_ = 0;
        drop_highlighted_index_.reset();
        shortcut_drop_cache_.clear();
        if (rename_controller_.IsRenaming()) {
            last_rename_end_msg_time_ = ::GetMessageTime();
            rename_controller_.CancelRename();
        }
        pending_batch_rename_paths_.clear();
        suppress_next_tab_rename_advance_ = false;
    }

    icon_repaint_queued_ = false;
    if (!is_incremental) {
        marquee_base_captured_ = false;
        marquee_base_selected_hashes_.clear();
        if (viewport_ && viewport_->GetMarqueeBox().IsArmed()) {
            viewport_->GetMarqueeBox().End();
        }
    }
    const bool prev_has_status_col = HasCloudStatusColumn();
    const bool prev_has_location_col = HasLocationColumn();
    const bool prev_storage_tiles = IsStorageTilesView();
    snapshot_ = std::move(snapshot);
    const bool cur_storage_tiles = IsStorageTilesView();
    if (prev_storage_tiles != cur_storage_tiles) {
        icon_key_cache_.clear();
        hovered_header_col_.reset();
        hovered_divider_col_.reset();
        dragging_divider_col_.reset();
        hovered_checkbox_index_.reset();
        SyncViewportModeAndMetrics();
        LayoutViewportAndScrollBars();
    } else if (prev_has_status_col != HasCloudStatusColumn() ||
               prev_has_location_col != HasLocationColumn()) {
        hovered_header_col_.reset();
        hovered_divider_col_.reset();
        dragging_divider_col_.reset();
        SyncHorizontalScrollBar();
    }
    const size_t visible_count = snapshot_ ? snapshot_->GetVisibleCount() : 0;

    if (btn_request_admin_) {
        const bool show_auth_btn =
            snapshot_ && snapshot_->status == EnumerationStatus::NetworkAuthRequired;
        const bool show_admin_btn =
            snapshot_ &&
            snapshot_->status == EnumerationStatus::AccessDenied &&
            !snapshot_->is_zip_archive_view &&
            !shell_view::NativeContextMenuHost::IsNetworkUncPath(snapshot_->folder_path);
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        if (show_auth_btn) {
            btn_request_admin_->SetText(is_en ? L"Enter credentials" : ZhUiC(L"输入凭据"));
            btn_request_admin_->SetIconGlyph(FluentIconGlyph::Lock, 16.0f);
            btn_request_admin_->SetVisible(true);
        } else if (show_admin_btn) {
            btn_request_admin_->SetText(
                is_en ? L"Request Administrator Access" : ZhUiC(L"获取管理员权限"));
            btn_request_admin_->SetIconGlyph(FluentIconGlyph::ShieldAdmin, 16.0f);
            btn_request_admin_->SetVisible(true);
        } else {
            btn_request_admin_->SetVisible(false);
        }
    }

    if (!is_incremental) {
        selected_id_hashes_.clear();
        focused_display_index_.reset();
        selection_anchor_index_.reset();

        for (const auto& sp : select_paths) {
            if (!sp.empty()) {
                selected_id_hashes_.insert(HashNormalizedPathFnv1a64(sp));
            }
        }
    }

    if (viewport_) {
        viewport_->SetItemCount(visible_count);
    }

    // Resolve focused_display_index_ from focused_path, select_paths, or prev_focused_hash
    const uint64_t target_focus_hash = !focused_path.empty()
        ? HashNormalizedPathFnv1a64(focused_path)
        : (!select_paths.empty() ? HashNormalizedPathFnv1a64(select_paths.front()) : prev_focused_hash);

    if (icon_cancel_gen_ && !is_incremental) {
        icon_cancel_gen_->fetch_add(1, std::memory_order_acq_rel);
    }
    InvalidateSelectionSummaryCache();
    last_marquee_hit_indices_.clear();

    if (snapshot_ && visible_count > 0) {
        if (!selected_id_hashes_.empty() || target_focus_hash != 0) {
            std::unordered_set<uint64_t> valid_selected;
            valid_selected.reserve(selected_id_hashes_.size());
            uint64_t valid_bytes = 0;
            for (size_t i = 0; i < visible_count; ++i) {
                const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
                if (selected_id_hashes_.contains(e.id_hash)) {
                    valid_selected.insert(e.id_hash);
                    if (!e.is_directory) {
                        valid_bytes += e.file_size;
                    }
                    if (!focused_display_index_.has_value()) {
                        focused_display_index_ = i;
                    }
                }
                if (target_focus_hash != 0 && e.id_hash == target_focus_hash) {
                    focused_display_index_ = i;
                }
            }
            selected_id_hashes_ = std::move(valid_selected);
            cached_selected_files_bytes_ = valid_bytes;
            selection_summary_cache_valid_ = true;
            selection_anchor_index_ = focused_display_index_;
        } else {
            cached_selected_files_bytes_ = 0;
            selection_summary_cache_valid_ = true;
            focused_display_index_.reset();
            selection_anchor_index_.reset();
        }
    } else {
        selected_id_hashes_.clear();
        cached_selected_files_bytes_ = 0;
        selection_summary_cache_valid_ = true;
        focused_display_index_.reset();
        selection_anchor_index_.reset();
    }

    if (armed_slow_rename_hash_ != 0 &&
        (selected_id_hashes_.size() != 1 || !selected_id_hashes_.contains(armed_slow_rename_hash_))) {
        CancelSlowRenameTimer();
    }

    // Restore or center scroll position while suppressing intermediate scroll-target
    // prefetches (which could otherwise prefetch with an inverted direction or at y=0
    // before EnsureItemVisible jumps to the focused item).
    deferred_icon_fetch_during_scroll_ = false;
    if (viewport_) {
        suppress_scroll_prefetch_ = true;
        if (is_incremental) {
            viewport_->ScrollToOffset(prev_scroll_y, false);
        } else if (center_selected_item && focused_display_index_.has_value()) {
            const RectF item_doc_rc = viewport_->GetItemDocumentRect(*focused_display_index_);
            const float vp_h = viewport_->GetViewportContentLocalRect().Height();
            const float centered_y = (std::max)(
                0.0f,
                item_doc_rc.Center().y - vp_h * 0.5f);
            viewport_->ScrollToOffset(centered_y, false);
        } else if (preserve_or_restore_anchor) {
            viewport_->ScrollToOffset(target_scroll_y_dip, false);
            if (target_scroll_y_dip <= 0.5f && focused_display_index_.has_value()) {
                viewport_->EnsureItemVisible(*focused_display_index_, false);
            }
        } else {
            viewport_->ScrollToOffset(0.0f, false);
        }
        suppress_scroll_prefetch_ = false;
        last_icon_window_scroll_y_dip_ = viewport_->GetScrollOffsetY();
    }

    SyncHorizontalScrollBar();
    // Reset prefetch tracking so opening a new folder always warms Frame-1 icons once
    // at the final restored scroll offset instead of waiting for WM_PAINT or first scroll.
    last_prefetch_target_y_dip_ = -1.0f;
    if (viewport_ && visible_count > 0) {
        PrefetchIconsForScrollTarget(viewport_->GetScrollOffsetY(), 1.0f);
    }

    // Auto-activate inline rename if a newly created folder is awaiting rename (Ctrl+Shift+N)
    if (!pending_auto_rename_created_path_.empty() && snapshot_ && visible_count > 0) {
        const uint64_t created_hash = HashNormalizedPathFnv1a64(pending_auto_rename_created_path_);
        for (size_t i = 0; i < visible_count; ++i) {
            if (snapshot_->GetSortedEntry(i).id_hash == created_hash) {
                pending_auto_rename_created_path_.clear();
                selected_id_hashes_ = {created_hash};
                focused_display_index_ = i;
                selection_anchor_index_ = i;
                if (viewport_) {
                    viewport_->EnsureItemVisible(i, false);
                }
                (void)BeginInlineRenameFocusedItem();
                break;
            }
        }
    }

    NotifySelectionChanged();
    Invalidate();
}

void FileListViewport::SelectAndScrollToPaths(
    std::span<const std::wstring> target_paths,
    bool center_vertically) {
    if (!snapshot_ || snapshot_->GetVisibleCount() == 0) {
        return;
    }

    selected_id_hashes_.clear();
    focused_display_index_.reset();
    InvalidateSelectionSummaryCache();

    for (const auto& p : target_paths) {
        if (!p.empty()) {
            selected_id_hashes_.insert(HashNormalizedPathFnv1a64(p));
        }
    }

    for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
        if (selected_id_hashes_.contains(snapshot_->GetSortedEntry(i).id_hash)) {
            focused_display_index_ = i;
            selection_anchor_index_ = i;
            break;
        }
    }

    if (focused_display_index_.has_value() && viewport_) {
        if (center_vertically) {
            const RectF item_doc_rc = viewport_->GetItemDocumentRect(*focused_display_index_);
            const float vp_h = viewport_->GetViewportContentLocalRect().Height();
            const float centered_y = (std::max)(0.0f, item_doc_rc.Center().y - vp_h * 0.5f);
            viewport_->ScrollToOffset(centered_y, true);
        } else {
            viewport_->EnsureItemVisible(*focused_display_index_, true);
        }
    }

    NotifySelectionChanged();
    Invalidate();
}

void FileListViewport::CaptureViewportAnchor(
    float& out_scroll_y_dip,
    std::vector<std::wstring>& out_selected_paths,
    std::wstring& out_focused_path) const {
    out_scroll_y_dip = viewport_ ? viewport_->GetScrollOffsetY() : 0.0f;
    out_selected_paths = GetSelectedPaths();
    out_focused_path.clear();
    if (snapshot_ && focused_display_index_.has_value() &&
        *focused_display_index_ < snapshot_->GetVisibleCount()) {
        out_focused_path = std::wstring(snapshot_->GetSortedEntry(*focused_display_index_).full_path);
    }
}

// ============================================================================
// View Mode, Columns & Sampled Top-32 Column Auto-Fit
// ============================================================================

void FileListViewport::SetViewMode(FileExplorerViewMode mode, bool notify_callback) {
    CancelSlowRenameTimer();
    if (view_mode_ == mode) {
        return;
    }
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
    view_mode_ = mode;
    if (icon_cancel_gen_) {
        icon_cancel_gen_->fetch_add(1, std::memory_order_acq_rel);
    }
    icon_key_cache_.clear();
    last_prefetch_target_y_dip_ = -1.0f;
    if (state_store_ != nullptr) {
        state_store_->SetViewMode(mode);
    }
    SyncViewportModeAndMetrics();
    SyncHorizontalScrollBar();
    if (viewport_ && snapshot_ && snapshot_->GetVisibleCount() > 0) {
        last_icon_window_scroll_y_dip_ = viewport_->GetScrollOffsetY();
        PrefetchIconsForScrollTarget(viewport_->GetScrollOffsetY(), 1.0f);
    }
    Invalidate();

    if (notify_callback && on_view_mode_changed_) {
        on_view_mode_changed_(mode);
    }
}

void FileListViewport::SetColumnWidths(const FileManagerColumnsState& cols) {
    columns_ = cols;
    columns_.ClampAll();
    SyncHorizontalScrollBar();
    Invalidate();
}

std::array<FileListDetailsColumnKind, 6> FileListViewport::GetActiveColumns() const noexcept {
    std::array<FileListDetailsColumnKind, 6> cols{};
    size_t idx = 0;
    cols[idx++] = FileListDetailsColumnKind::Name;
    if (HasCloudStatusColumn()) {
        cols[idx++] = FileListDetailsColumnKind::CloudStatus;
    }
    if (HasLocationColumn()) {
        cols[idx++] = FileListDetailsColumnKind::Location;
    }
    cols[idx++] = FileListDetailsColumnKind::Date;
    cols[idx++] = FileListDetailsColumnKind::Type;
    cols[idx++] = FileListDetailsColumnKind::Size;
    return cols;
}

float FileListViewport::GetTotalColumnsWidthDip() const noexcept {
    return columns_.col_name_width_dip +
           (HasCloudStatusColumn() ? col_status_width_dip_ : 0.0f) +
           (HasLocationColumn() ? columns_.col_location_width_dip : 0.0f) +
           columns_.col_date_width_dip +
           columns_.col_type_width_dip +
           columns_.col_size_width_dip;
}

float FileListViewport::GetDetailsContentRightEdgeDip() const noexcept {
    return (std::max)(0.0f, GetTotalColumnsWidthDip() - horizontal_scroll_dip_);
}

bool FileListViewport::IsPointInDetailsRightBlankZone(PointF local_pos_dip) const noexcept {
    return IsEffectiveDetailsView() &&
           local_pos_dip.x > GetDetailsContentRightEdgeDip();
}

void FileListViewport::HandleBlankAreaContextMenu(const ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
    if (!rename_controller_.IsRenaming()) {
        RequestFocus();
    }
    HandleItemContextMenu(std::nullopt, event);
}

std::array<float, 6> FileListViewport::GetColumnWidthsArray() const noexcept {
    const auto cols = GetActiveColumns();
    const size_t count = GetActiveColumnCount();
    std::array<float, 6> widths{};
    for (size_t i = 0; i < count; ++i) {
        switch (cols[i]) {
            case FileListDetailsColumnKind::Name:
                widths[i] = columns_.col_name_width_dip;
                break;
            case FileListDetailsColumnKind::CloudStatus:
                widths[i] = col_status_width_dip_;
                break;
            case FileListDetailsColumnKind::Location:
                widths[i] = columns_.col_location_width_dip;
                break;
            case FileListDetailsColumnKind::Date:
                widths[i] = columns_.col_date_width_dip;
                break;
            case FileListDetailsColumnKind::Type:
                widths[i] = columns_.col_type_width_dip;
                break;
            case FileListDetailsColumnKind::Size:
                widths[i] = columns_.col_size_width_dip;
                break;
        }
    }
    return widths;
}

void FileListViewport::SetColumnWidthByIndex(size_t col_index, float width_dip) {
    CommitInlineRenameIfActive();
    const size_t col_count = GetActiveColumnCount();
    if (col_index >= col_count) {
        return;
    }
    const FileListDetailsColumnKind kind = GetActiveColumns()[col_index];
    if (kind == FileListDetailsColumnKind::CloudStatus) {
        col_status_width_dip_ = std::clamp(width_dip, 48.0f, 160.0f);
        SyncHorizontalScrollBar();
        Invalidate();
        return;
    }
    if (kind == FileListDetailsColumnKind::Location) {
        columns_.col_location_width_dip = std::clamp(
            width_dip, FileManagerColumnsState::kMinColumnWidthDip, 1280.0f);
        if (state_store_ != nullptr) {
            state_store_->SetSearchLocationColumnWidth(columns_.col_location_width_dip);
        }
        SyncHorizontalScrollBar();
        Invalidate();
        return;
    }

    const float clamped = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, width_dip);
    switch (kind) {
        case FileListDetailsColumnKind::Name:
            columns_.col_name_width_dip = clamped;
            break;
        case FileListDetailsColumnKind::Date:
            columns_.col_date_width_dip = clamped;
            break;
        case FileListDetailsColumnKind::Type:
            columns_.col_type_width_dip = clamped;
            break;
        case FileListDetailsColumnKind::Size:
            columns_.col_size_width_dip = clamped;
            break;
        default:
            return;
    }
    if (state_store_ != nullptr) {
        state_store_->SetDetailsColumnWidths(
            columns_.col_name_width_dip,
            columns_.col_date_width_dip,
            columns_.col_type_width_dip,
            columns_.col_size_width_dip);
    }
    SyncHorizontalScrollBar();
    Invalidate();
}

std::wstring FileListViewport::GetTooltipTextAtViewportPoint(PointF viewport_local_pos_dip) const {
    if (!snapshot_ || !viewport_) {
        return {};
    }
    const bool details_view = IsEffectiveDetailsView();
    if (details_view && viewport_local_pos_dip.y < kDetailsHeaderHeightDip) {
        return {};
    }
    if (details_view && IsPointInDetailsRightBlankZone(viewport_local_pos_dip)) {
        return {};
    }

    const auto hit_idx = viewport_->HitTestItemAtViewportLocalPoint(viewport_local_pos_dip);
    if (!hit_idx.has_value() || *hit_idx >= snapshot_->GetVisibleCount()) {
        return {};
    }
    const DirectoryEntry& entry = snapshot_->GetSortedEntry(*hit_idx);

    if (details_view && HasCloudStatusColumn()) {
        const float status_left = columns_.col_name_width_dip - horizontal_scroll_dip_;
        const float status_right = status_left + col_status_width_dip_;
        if (viewport_local_pos_dip.x >= status_left && viewport_local_pos_dip.x < status_right) {
            return shell_view::CloudSyncRootManager::GetCloudSyncStateLabel(entry.cloud_sync_state);
        }
    }

    if (snapshot_->is_search_result && !entry.full_path.empty()) {
        return ExtractParentDirectoryPath(entry.full_path);
    }
    return {};
}

void FileListViewport::AutoFitColumnWidthSampled(size_t column_index) {
    const size_t col_count = GetActiveColumnCount();
    if (column_index >= col_count || !snapshot_) {
        return;
    }

    const FileListDetailsColumnKind col_kind = GetActiveColumns()[column_index];
    const bool use_date_added = ShouldUseDateAddedColumn(snapshot_.get());
    if (col_kind == FileListDetailsColumnKind::CloudStatus) {
        float status_w = 58.0f;
        if (brush_cache_ != nullptr) {
            if (auto hdr_layout = brush_cache_->CreateTextLayout(
                    Tr(StringId::FileMgrColStatus),
                    TextFormatRole::BodyStrong,
                    4096.0f,
                    kDetailsHeaderHeightDip,
                    false)) {
                DWRITE_TEXT_METRICS hdr_tm{};
                if (SUCCEEDED(hdr_layout->GetMetrics(&hdr_tm))) {
                    status_w = (std::max)(
                        status_w,
                        std::ceil(hdr_tm.widthIncludingTrailingWhitespace) + 28.0f);
                }
            }
        }
        SetColumnWidthByIndex(column_index, status_w);
        return;
    }

    // Collect candidate display indices:
    // 1. All currently visible rows in the viewport
    // 2. Top-32 longest candidates across the entire snapshot by visual character weight
    std::vector<size_t> candidates;
    candidates.reserve(96);

    if (viewport_) {
        const ui::VisibleIndexRange vis = viewport_->ComputeVisibleIndexRange();
        for (size_t i = vis.first_index; i < vis.end_index && i < snapshot_->GetVisibleCount(); ++i) {
            candidates.push_back(i);
        }
    }

    const size_t total = snapshot_->GetVisibleCount();
    struct WeightedCandidate {
        uint16_t weight = 0;
        size_t display_index = 0;
    };
    std::array<WeightedCandidate, kTopSampledAutoFitCandidates> top_k{};
    size_t top_k_count = 0;
    uint16_t min_weight_in_top_k = 0;
    size_t min_slot_in_top_k = 0;

    for (size_t i = 0; i < total; ++i) {
        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
        const uint16_t w = (col_kind == FileListDetailsColumnKind::Name)
            ? e.visual_name_weight
            : DirectoryEnumerator::ComputeVisualLengthWeight(
                  GetEntryColumnText(e, col_kind, use_date_added));
        if (w == 0) {
            continue;
        }
        if (top_k_count < kTopSampledAutoFitCandidates) {
            top_k[top_k_count++] = WeightedCandidate{w, i};
            if (top_k_count == kTopSampledAutoFitCandidates) {
                min_weight_in_top_k = top_k[0].weight;
                min_slot_in_top_k = 0;
                for (size_t s = 1; s < kTopSampledAutoFitCandidates; ++s) {
                    if (top_k[s].weight < min_weight_in_top_k) {
                        min_weight_in_top_k = top_k[s].weight;
                        min_slot_in_top_k = s;
                    }
                }
            }
        } else if (w > min_weight_in_top_k) {
            top_k[min_slot_in_top_k] = WeightedCandidate{w, i};
            min_weight_in_top_k = top_k[0].weight;
            min_slot_in_top_k = 0;
            for (size_t s = 1; s < kTopSampledAutoFitCandidates; ++s) {
                if (top_k[s].weight < min_weight_in_top_k) {
                    min_weight_in_top_k = top_k[s].weight;
                    min_slot_in_top_k = s;
                }
            }
        }
    }

    for (size_t s = 0; s < top_k_count; ++s) {
        candidates.push_back(top_k[s].display_index);
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

    // Exact DirectWrite pixel width measurement over ONLY:
    //   1. Column header title (+ sort indicator space)
    //   2. Currently visible viewport rows + Top-32 visual-weight candidates (< 0.3ms on 100K items)
    float max_text_width_dip = 48.0f;
    if (brush_cache_ != nullptr) {
        if (auto hdr_layout = brush_cache_->CreateTextLayout(
                Tr(GetColumnHeaderTitleId(col_kind, use_date_added)),
                TextFormatRole::BodyStrong,
                4096.0f,
                kDetailsHeaderHeightDip,
                false)) {
            DWRITE_TEXT_METRICS hdr_tm{};
            if (SUCCEEDED(hdr_layout->GetMetrics(&hdr_tm))) {
                max_text_width_dip = (std::max)(
                    max_text_width_dip,
                    std::ceil(hdr_tm.widthIncludingTrailingWhitespace) + 20.0f);
            }
        }
    }

    const TextFormatRole cell_role =
        (col_kind == FileListDetailsColumnKind::Name) ? TextFormatRole::Body : TextFormatRole::Caption;
    for (size_t idx : candidates) {
        const DirectoryEntry& e = snapshot_->GetSortedEntry(idx);
        const std::wstring_view text = GetEntryColumnText(e, col_kind, use_date_added);
        if (text.empty()) {
            continue;
        }
        float measured_w = 0.0f;
        if (brush_cache_ != nullptr) {
            if (auto layout = brush_cache_->CreateTextLayout(
                    text,
                    cell_role,
                    8192.0f,
                    kDetailsRowHeightDip,
                    false)) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    measured_w = std::ceil(tm.widthIncludingTrailingWhitespace);
                }
            }
        }
        if (measured_w <= 0.0f) {
            measured_w = static_cast<float>(DirectoryEnumerator::ComputeVisualLengthWeight(text)) * 7.6f;
        }
        max_text_width_dip = (std::max)(max_text_width_dip, measured_w);
    }

    const float padding_dip =
        (col_kind == FileListDetailsColumnKind::Name) ? (GetDetailsTextLeftOffsetDip() + 20.0f) : 24.0f;
    const float final_width = std::clamp(
        max_text_width_dip + padding_dip,
        FileManagerColumnsState::kMinColumnWidthDip,
        1280.0f);
    SetColumnWidthByIndex(column_index, final_width);
}

ui::GridParams FileListViewport::GetActiveGridParams() const noexcept {
    return IsStorageTilesView()
        ? MakeStorageTilesGridParams()
        : MakeGridParamsForMode(view_mode_);
}

void FileListViewport::SyncViewportModeAndMetrics() {
    if (!viewport_) {
        return;
    }
    if (IsEffectiveDetailsView()) {
        viewport_->MutableLayoutConstraint().padding = ThicknessF{0.0f, 0.0f, 0.0f, 0.0f};
        viewport_->SetViewMode(ui::VirtualizedViewMode::List);
        viewport_->SetHeaderHeight(kDetailsHeaderHeightDip);
        viewport_->SetListRowHeight(kDetailsRowHeightDip, 0.0f);
    } else {
        if (IsStorageTilesView()) {
            constexpr float kTileW = 276.0f;
            constexpr float kContentPad = 24.0f;
            const float view_w = GetLocalBounds().Width();
            const float pad_x = (view_w <= 0.0f || view_w >= kTileW + kContentPad * 2.0f)
                ? kContentPad
                : std::clamp((view_w - 220.0f) * 0.1f + 10.0f, 8.0f, kContentPad);
            viewport_->MutableLayoutConstraint().padding = ThicknessF{pad_x, 18.0f, pad_x, 24.0f};
        } else {
            viewport_->MutableLayoutConstraint().padding = ThicknessF{0.0f, 0.0f, 0.0f, 0.0f};
        }
        viewport_->SetViewMode(ui::VirtualizedViewMode::Grid);
        viewport_->SetHeaderHeight(0.0f);
        viewport_->SetGridCellParams(GetActiveGridParams());
    }
}

void FileListViewport::SyncHorizontalScrollBar() {
    LayoutViewportAndScrollBars();
}

void FileListViewport::LayoutViewportAndScrollBars() {
    const RectF local = GetLocalBounds();
    auto get_v_sb_reserve = [this]() -> float {
        if (viewport_) {
            if (auto* v_sb = viewport_->GetVerticalScrollBar(); v_sb && v_sb->IsScrollable()) {
                return ui::ScrollBarControl::kTrackSlotThicknessDip;
            }
        }
        return 0.0f;
    };
    auto sync_h_sb_for_width = [this](float avail_w) -> bool {
        if (!h_scrollbar_) {
            return false;
        }
        if (!IsEffectiveDetailsView()) {
            horizontal_scroll_dip_ = 0.0f;
            h_smooth_scroll_.Cancel(GetHost(), 0.0f);
            h_scrollbar_->SetVisible(false);
            return false;
        }
        const float total_cols_w = GetTotalColumnsWidthDip();
        h_scrollbar_->SetMetrics(total_cols_w, (std::max)(0.0f, avail_w), horizontal_scroll_dip_);
        horizontal_scroll_dip_ = h_scrollbar_->GetScrollOffset();
        h_smooth_scroll_.UpdateBounds(GetHost(), horizontal_scroll_dip_, h_scrollbar_->GetMaxScrollOffset());
        const bool scrollable = h_scrollbar_->IsScrollable();
        h_scrollbar_->SetVisible(scrollable);
        return scrollable;
    };

    if (local.IsEmpty()) {
        (void)sync_h_sb_for_width(0.0f);
        return;
    }

    float v_sb_w = get_v_sb_reserve();
    bool h_visible = sync_h_sb_for_width(local.Width() - v_sb_w);
    float h_sb_height = h_visible ? ui::ScrollBarControl::kTrackSlotThicknessDip : 0.0f;

    if (viewport_) {
        if (IsStorageTilesView()) {
            constexpr float kTileW = 276.0f;
            constexpr float kContentPad = 24.0f;
            const float view_w = local.Width();
            const float pad_x = (view_w <= 0.0f || view_w >= kTileW + kContentPad * 2.0f)
                ? kContentPad
                : std::clamp((view_w - 220.0f) * 0.1f + 10.0f, 8.0f, kContentPad);
            viewport_->MutableLayoutConstraint().padding = ThicknessF{pad_x, 18.0f, pad_x, 24.0f};
        } else {
            viewport_->MutableLayoutConstraint().padding = ThicknessF{0.0f, 0.0f, 0.0f, 0.0f};
        }
        viewport_->Arrange(
            RectF::FromXYWH(0.0f, 0.0f, local.Width(), (std::max)(0.0f, local.Height() - h_sb_height)));
    }

    const float updated_v_sb_w = get_v_sb_reserve();
    const bool updated_h_visible = sync_h_sb_for_width(local.Width() - updated_v_sb_w);
    if (updated_h_visible != h_visible) {
        h_visible = updated_h_visible;
        h_sb_height = h_visible ? ui::ScrollBarControl::kTrackSlotThicknessDip : 0.0f;
        if (viewport_) {
            viewport_->Arrange(
                RectF::FromXYWH(0.0f, 0.0f, local.Width(), (std::max)(0.0f, local.Height() - h_sb_height)));
        }
        v_sb_w = get_v_sb_reserve();
        (void)sync_h_sb_for_width(local.Width() - v_sb_w);
    } else {
        v_sb_w = updated_v_sb_w;
    }

    if (h_scrollbar_) {
        h_scrollbar_->Arrange(
            RectF::FromXYWH(
                0.0f,
                (std::max)(0.0f, local.Height() - h_sb_height),
                (std::max)(0.0f, local.Width() - v_sb_w),
                h_sb_height));
    }
}

void FileListViewport::Arrange(const RectF& final_rect_dip) {
    const RectF prev_bounds = GetBounds();
    Widget::Arrange(final_rect_dip);

    if (rename_controller_.IsRenaming() &&
        (std::abs(prev_bounds.Width() - final_rect_dip.Width()) > 0.5f ||
         std::abs(prev_bounds.Height() - final_rect_dip.Height()) > 0.5f)) {
        CommitInlineRenameIfActive();
        if (rename_controller_.IsRenaming()) {
            rename_controller_.CancelRename();
            pending_batch_rename_paths_.clear();
            suppress_next_tab_rename_advance_ = false;
        }
    }

    const RectF local = GetLocalBounds();
    LayoutViewportAndScrollBars();
    if (viewport_ && last_prefetch_target_y_dip_ < 0.0f &&
        snapshot_ && snapshot_->GetVisibleCount() > 0) {
        PrefetchIconsForScrollTarget(viewport_->GetScrollOffsetY(), 1.0f);
    }

    if (btn_request_admin_) {
        constexpr float kBtnW = 190.0f;
        constexpr float kBtnH = 36.0f;
        btn_request_admin_->Arrange(RectF::FromXYWH(
            (local.Width() - kBtnW) * 0.5f,
            local.Height() * 0.5f + 16.0f,
            kBtnW,
            kBtnH));
    }
}

// ============================================================================
// Painting (Details Header, 4-Column Rows, Grid Cells & Empty/AccessDenied Hint)
// ============================================================================

void FileListViewport::NotifyHostPointerSessionEnded() noexcept {
    marquee_base_captured_ = false;
    marquee_base_selected_hashes_.clear();
}

void FileListViewport::CancelPendingIconRequests() noexcept {
    if (icon_cancel_gen_) {
        icon_cancel_gen_->fetch_add(1, std::memory_order_acq_rel);
    }
    deferred_icon_fetch_during_scroll_ = false;
    last_prefetch_target_y_dip_ = -1.0f;
}

shell_view::IconExtractionRequest FileListViewport::BuildIconExtractionRequest(
    const DirectoryEntry& entry,
    uint32_t dpi) const {
    shell_view::IconExtractionRequest req{};
    req.path_or_aumid = entry.is_storage_volume
        ? shell_view::PortableDeviceManager::BuildStorageIconRequestPath(entry.is_removable_storage)
        : std::wstring(entry.full_path);
    req.item_kind = entry.kind;
    const bool is_storage_tiles = IsStorageTilesView();
    if (is_storage_tiles) {
        const int32_t raw_px = DipToPhysical(48.0f, dpi);
        req.target_size_px = static_cast<uint32_t>(std::clamp(raw_px, 32, 256));
    } else if (view_mode_ == FileExplorerViewMode::Details) {
        const int32_t raw_px = DipToPhysical(kDetailsRowIconSizeDip, dpi);
        req.target_size_px = static_cast<uint32_t>(std::clamp(raw_px, 16, 256));
    } else {
        const shell_view::IconSizeTier tier = MapViewModeToIconTier(view_mode_);
        req.target_size_px = shell_view::ResolveTierPhysicalSizePx(tier, dpi);
    }
    req.file_attributes = entry.file_attributes;
    req.is_cloud_reparse_only =
        entry.file_attributes != INVALID_FILE_ATTRIBUTES &&
        ((entry.file_attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) &&
        !entry.is_reparse_point;
    if (entry.kind == shell_view::ShellItemKind::Directory) {
        req.folder_content_stamp = entry.last_write_time_100ns;
    }
    if (entry.kind == shell_view::ShellItemKind::VirtualRecycleBin) {
        if (desktop_model_ != nullptr) {
            req.is_recycle_bin_empty = desktop_model_->IsRecycleBinEmpty();
        } else {
            SHQUERYRBINFO rb_info{};
            rb_info.cbSize = sizeof(rb_info);
            if (SUCCEEDED(::SHQueryRecycleBinW(nullptr, &rb_info))) {
                req.is_recycle_bin_empty = (rb_info.i64NumItems <= 0 && rb_info.i64Size <= 0);
            }
        }
    }
    if (entry.is_shortcut || entry.is_reparse_point) {
        req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::ShortcutArrow;
    }
    // In Grid views, draw crisp 4-state cloud sync badges on the icon corner.
    // In Details view, sync status is shown in the dedicated Status column to keep 18px icons crisp.
    if (!is_storage_tiles && view_mode_ != FileExplorerViewMode::Details) {
        if (entry.cloud_sync_state != shell_view::CloudSyncState::None) {
            req.overlay_flags =
                req.overlay_flags | shell_view::CloudSyncStateToOverlayFlag(entry.cloud_sync_state);
        } else if (entry.is_cloud_placeholder &&
                   !shell_view::CloudSyncRootManager::IsExcludedCloudAttributes(entry.file_attributes)) {
            req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::CloudOnlineOnly;
        }
    }
    // Deep-Water Guard 1: Never read file stream for cloud placeholders or virtual .zip entries!
    const bool is_unhydrated_cloud =
        entry.is_cloud_placeholder ||
        entry.cloud_sync_state == shell_view::CloudSyncState::OnlineOnly;
    req.allow_content_thumbnail =
        !is_storage_tiles &&
        (view_mode_ != FileExplorerViewMode::Details) &&
        !is_unhydrated_cloud &&
        !(snapshot_ && snapshot_->is_zip_archive_view);
    req.callback_owner_id = reinterpret_cast<uint64_t>(this);
    return req;
}

uint32_t FileListViewport::ResolveCurrentDpi() const noexcept {
    if (const auto* host = GetHost(); host != nullptr && host->GetDpi() > 0) {
        return host->GetDpi();
    }
    if (last_paint_dpi_ > 0) {
        return last_paint_dpi_;
    }
    const uint32_t sys_dpi = ::GetDpiForSystem();
    return (sys_dpi > 0) ? sys_dpi : 96u;
}

void FileListViewport::PrefetchIconsForScrollTarget(
    float target_offset_y_dip,
    float direction_sign) {
    if (icon_pipeline_ == nullptr || !snapshot_ || !viewport_) {
        return;
    }
    const size_t total = snapshot_->GetVisibleCount();
    if (total == 0) {
        return;
    }
    const float raw_vp_h = viewport_->GetViewportContentLocalRect().Height();
    if (raw_vp_h < 32.0f) {
        // Viewport has not been arranged yet; Arrange() will invoke prefetch once sized.
        return;
    }
    if (last_prefetch_target_y_dip_ >= 0.0f &&
        std::abs(target_offset_y_dip - last_prefetch_target_y_dip_) < 16.0f) {
        return;
    }
    last_prefetch_target_y_dip_ = target_offset_y_dip;

    const uint32_t dpi = ResolveCurrentDpi();
    const float vp_h = (std::max)(200.0f, raw_vp_h);
    if (icon_cancel_gen_ &&
        std::abs(target_offset_y_dip - last_icon_window_scroll_y_dip_) > vp_h * 1.5f) {
        icon_cancel_gen_->fetch_add(1, std::memory_order_acq_rel);
        last_icon_window_scroll_y_dip_ = target_offset_y_dip;
    }
    const uint64_t cancel_gen =
        icon_cancel_gen_ ? icon_cancel_gen_->load(std::memory_order_acquire) : 0u;

    // Prefetch the exact analytical landing viewport first, plus directional lookahead rows,
    // so icons and thumbnails decode during the ~120-160ms smooth-scroll flight instead of
    // waiting until scrolling stops.
    const bool is_grid = !IsEffectiveDetailsView();
    const uint32_t leading_rows = is_grid ? 1u : ((direction_sign < 0.0f) ? 4u : 1u);
    const uint32_t trailing_rows = is_grid ? 2u : ((direction_sign >= 0.0f) ? 5u : 1u);
    const ui::VisibleIndexRange core_range =
        viewport_->ComputeVisibleIndexRangeAtOffset(target_offset_y_dip, 0u, 0u);
    const ui::VisibleIndexRange ext_range =
        viewport_->ComputeVisibleIndexRangeAtOffset(
            target_offset_y_dip, leading_rows, trailing_rows);

    const size_t core_first = (std::min)(core_range.first_index, total);
    const size_t core_end = (std::min)(core_range.end_index, total);
    const size_t ext_first = (std::min)(ext_range.first_index, total);
    const size_t ext_end = (std::min)(ext_range.end_index, total);

    const uint64_t snap_gen = snapshot_->generation_id;
    const bool cur_storage_tiles = IsStorageTilesView();
    if (icon_key_cache_snap_gen_ != snap_gen ||
        icon_key_cache_view_mode_ != view_mode_ ||
        icon_key_cache_storage_tiles_ != cur_storage_tiles ||
        icon_key_cache_dpi_ != dpi) {
        icon_key_cache_.clear();
        icon_key_cache_snap_gen_ = snap_gen;
        icon_key_cache_view_mode_ = view_mode_;
        icon_key_cache_storage_tiles_ = cur_storage_tiles;
        icon_key_cache_dpi_ = dpi;
    }

    struct PendingPrefetchItem {
        size_t idx = 0;
        shell_view::IconExtractionRequest req{};
    };

    const uint32_t max_core = is_grid ? 48u : 40u;
    const uint32_t max_total = is_grid ? 60u : 52u;
    std::vector<PendingPrefetchItem> core_reqs;
    std::vector<PendingPrefetchItem> extra_reqs;
    core_reqs.reserve((std::min)(static_cast<size_t>(max_core), core_end - core_first));
    extra_reqs.reserve(16u);

    auto collect_item = [&](size_t idx, std::vector<PendingPrefetchItem>& out, uint32_t limit) {
        if (out.size() >= limit) {
            return;
        }
        const DirectoryEntry& entry_ref = snapshot_->GetSortedEntry(idx);
        const bool can_cache_key = (entry_ref.kind != shell_view::ShellItemKind::VirtualRecycleBin);
        if (can_cache_key) {
            if (auto it = icon_key_cache_.find(entry_ref.id_hash); it != icon_key_cache_.end()) {
                const uint64_t lookup_key = it->second.pure_shared_type
                                                ? it->second.fallback_type_key
                                                : it->second.primary_key;
                if (lookup_key != 0 && icon_pipeline_->FindCachedTexture(lookup_key) != nullptr) {
                    return;
                }
            }
        }

        shell_view::IconExtractionRequest req = BuildIconExtractionRequest(entry_ref, dpi);
        if (icon_cancel_gen_) {
            req.cancel_token = icon_cancel_gen_;
            req.cancel_generation = cancel_gen;
        }
        if (can_cache_key && !icon_key_cache_.contains(entry_ref.id_hash)) {
            if (icon_key_cache_.size() >= 2048u) {
                icon_key_cache_.clear();
            }
            CachedIconKeySlot slot{};
            slot.pure_shared_type = shell_view::IconExtractionPipeline::CanUsePureSharedTypeIcon(req);
            slot.fallback_type_key = shell_view::IconExtractionPipeline::ComputeSharedTypeIconKey(req);
            slot.primary_key = slot.pure_shared_type
                                   ? slot.fallback_type_key
                                   : icon_pipeline_->ComputeRequestKey(req);
            icon_key_cache_[entry_ref.id_hash] = slot;
        }

        bool needs_async = false;
        (void)icon_pipeline_->TryGetCachedOrFastTypeIcon(
            req,
            core::TextureCacheTier::DynamicLru,
            &needs_async);
        if (!needs_async) {
            return;
        }
        out.push_back(PendingPrefetchItem{idx, std::move(req)});
    };

    for (size_t idx = core_first; idx < core_end; ++idx) {
        collect_item(idx, core_reqs, max_core);
    }

    const uint32_t extra_budget =
        (core_reqs.size() < max_total)
            ? static_cast<uint32_t>(max_total - core_reqs.size())
            : 0u;
    if (extra_budget > 0u) {
        if (direction_sign >= 0.0f) {
            for (size_t idx = core_end; idx < ext_end && extra_reqs.size() < extra_budget; ++idx) {
                collect_item(idx, extra_reqs, extra_budget);
            }
            for (size_t idx = core_first; idx > ext_first && extra_reqs.size() < extra_budget; --idx) {
                collect_item(idx - 1u, extra_reqs, extra_budget);
            }
        } else {
            for (size_t idx = core_first; idx > ext_first && extra_reqs.size() < extra_budget; --idx) {
                collect_item(idx - 1u, extra_reqs, extra_budget);
            }
            for (size_t idx = core_end; idx < ext_end && extra_reqs.size() < extra_budget; ++idx) {
                collect_item(idx, extra_reqs, extra_budget);
            }
        }
    }

    const auto alive = alive_token_;
    auto dispatch_item = [&](const PendingPrefetchItem& item) {
        const size_t idx = item.idx;
        (void)icon_pipeline_->RequestIconAsync(
            item.req,
            core::TextureCacheTier::DynamicLru,
            [this, alive, snap_gen, idx](uint64_t, ID2D1Bitmap1*) {
                if (!alive || !alive->load(std::memory_order_acquire) || !snapshot_ || !viewport_) {
                    return;
                }
                if (snapshot_->generation_id != snap_gen) {
                    return;
                }
                const ui::VisibleIndexRange vis = viewport_->ComputeVisibleIndexRange();
                if (idx >= vis.first_index && idx < vis.end_index) {
                    RequestCoalescedIconRepaint();
                }
            });
    };

    // ThreadPool MTA workers pop their local deques LIFO: wake idle workers with the top
    // 3 landing items first, push lookahead rows underneath, then push remaining landing
    // items in reverse so visible landing rows decode top-to-bottom before off-screen rows.
    const size_t immediate_core = (std::min)(size_t{3}, core_reqs.size());
    for (size_t i = 0; i < immediate_core; ++i) {
        dispatch_item(core_reqs[i]);
    }
    for (size_t i = extra_reqs.size(); i > 0; --i) {
        dispatch_item(extra_reqs[i - 1u]);
    }
    for (size_t i = core_reqs.size(); i > immediate_core; --i) {
        dispatch_item(core_reqs[i - 1u]);
    }
}

void FileListViewport::RequestCoalescedIconRepaint() {
    if (icon_repaint_queued_) {
        return;
    }
    icon_repaint_queued_ = true;
    Invalidate();
}

void FileListViewport::OnPaint(const ui::PaintContext& ctx) {
    icon_repaint_queued_ = false;
    if (marquee_base_captured_ && viewport_ != nullptr && !viewport_->GetMarqueeBox().IsArmed()) {
        marquee_base_captured_ = false;
        marquee_base_selected_hashes_.clear();
    }
    if (!ctx.IsValid()) {
        return;
    }
    if (brush_cache_ == nullptr) {
        brush_cache_ = ctx.brushes;
    }
    const uint64_t cur_snap_gen = snapshot_ ? snapshot_->generation_id : 0u;
    const bool cur_storage_tiles = IsStorageTilesView();
    if (icon_key_cache_snap_gen_ != cur_snap_gen ||
        icon_key_cache_view_mode_ != view_mode_ ||
        icon_key_cache_storage_tiles_ != cur_storage_tiles ||
        icon_key_cache_dpi_ != ctx.dpi) {
        icon_key_cache_.clear();
        icon_key_cache_snap_gen_ = cur_snap_gen;
        icon_key_cache_view_mode_ = view_mode_;
        icon_key_cache_storage_tiles_ = cur_storage_tiles;
        icon_key_cache_dpi_ = ctx.dpi;
    }
    frame_grid_label_format_ =
        (!cur_storage_tiles && view_mode_ != FileExplorerViewMode::Details)
            ? ctx.brushes->GetOrCreateTextFormat(
                  L"Segoe UI Variable Text",
                  12.0f,
                  DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_FONT_STYLE_NORMAL,
                  DWRITE_TEXT_ALIGNMENT_CENTER,
                  DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                  DWRITE_WORD_WRAPPING_WRAP)
            : nullptr;
    const RectF local = GetLocalBounds();
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    if (auto* bg = ctx.brushes->GetOrCreateSolidBrush(surf_pal.content_canvas)) {
        ctx.dc->FillRectangle(D2D1::RectF(local.left, local.top, local.right, local.bottom), bg);
    }
}

void FileListViewport::OnPaintOverlay(const ui::PaintContext& ctx) {
    frame_grid_label_format_ = nullptr;
    if (!ctx.IsValid()) {
        return;
    }

    if (IsEffectiveDetailsView()) {
        PaintDetailsHeaderBar(ctx);
    }

    // Empty folder, Empty search result, or Access Denied centered hint
    if (!snapshot_ || snapshot_->GetVisibleCount() == 0) {
        const RectF local = GetLocalBounds();
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        std::wstring hint_text;
        FluentIconGlyph hint_glyph = FluentIconGlyph::FolderOpen;
        ThemeBrushRole glyph_role = ThemeBrushRole::TextDisabled;

        if (snapshot_ && snapshot_->status == EnumerationStatus::NetworkAuthRequired) {
            hint_text = is_en
                ? L"Network credentials are required to access this location."
                : ZhUiC(L"访问此网络位置需要输入凭据");
            hint_glyph = FluentIconGlyph::Lock;
            glyph_role = ThemeBrushRole::Warning;
        } else if (snapshot_ && snapshot_->status == EnumerationStatus::AccessDenied) {
            if (snapshot_->is_zip_archive_view) {
                hint_text = is_en
                    ? L"You don't currently have permission to access this archive."
                    : ZhUiC(L"当前无权访问此压缩包");
            } else {
                hint_text = is_en
                    ? L"You don't currently have permission to access this folder."
                    : ZhUiC(L"当前无权访问此文件夹");
            }
            hint_glyph = FluentIconGlyph::ShieldAdmin;
            glyph_role = ThemeBrushRole::Warning;
        } else if (snapshot_ && snapshot_->status == EnumerationStatus::InvalidArchive) {
            hint_text = is_en
                ? L"This ZIP archive is invalid or corrupted."
                : ZhUiC(L"无法打开此压缩包，文件无效或已损坏");
            hint_glyph = FluentIconGlyph::ErrorBadge;
            glyph_role = ThemeBrushRole::Danger;
        } else if (snapshot_ && snapshot_->status == EnumerationStatus::NotADirectory) {
            hint_text = is_en
                ? L"The specified path is not a folder."
                : ZhUiC(L"指定的路径不是文件夹");
            hint_glyph = FluentIconGlyph::ErrorBadge;
            glyph_role = ThemeBrushRole::Danger;
        } else if (snapshot_ && snapshot_->status == EnumerationStatus::PathNotFound) {
            if (shell_view::IsUncHostRootPath(snapshot_->folder_path)) {
                hint_text = is_en
                    ? L"Cannot connect to the network host."
                    : ZhUiC(L"无法连接到指定的网络主机");
                hint_glyph = FluentIconGlyph::NetworkOffline;
            } else {
                hint_text = is_en ? L"The specified folder does not exist." : ZhUiC(L"无法找到指定的路径");
                hint_glyph = FluentIconGlyph::ErrorBadge;
            }
            glyph_role = ThemeBrushRole::Danger;
        } else if (snapshot_ && snapshot_->status == EnumerationStatus::IoError) {
            const DWORD io_err = static_cast<DWORD>(snapshot_->win32_error_code);
            const wchar_t drv = os::DriveStorageUtils::TryExtractDriveLetter(snapshot_->folder_path);
            if (io_err == ERROR_NOT_READY ||
                io_err == ERROR_NO_MEDIA_IN_DRIVE ||
                io_err == ERROR_MEDIA_CHANGED) {
                if (drv >= L'A' && drv <= L'Z') {
                    hint_text = is_en
                        ? (std::wstring(L"Please insert a disc into drive (") + drv + L":).")
                        : (std::wstring(ZhUi(L"请将光盘插入驱动器 (")) + drv + L":)");
                } else {
                    hint_text = is_en ? L"Please insert a disc." : ZhUiC(L"请插入光盘");
                }
                hint_glyph = FluentIconGlyph::OpticalDisc;
                glyph_role = ThemeBrushRole::TextDisabled;
            } else {
                hint_text = is_en
                    ? L"This drive or folder is currently unavailable."
                    : ZhUiC(L"当前无法访问此驱动器或文件夹");
                hint_glyph = FluentIconGlyph::ErrorBadge;
                glyph_role = ThemeBrushRole::Danger;
            }
        } else if (snapshot_ && snapshot_->is_search_result) {
            if (snapshot_->search_in_progress) {
                hint_text = is_en ? L"Searching..." : ZhUiC(L"正在搜索...");
            } else {
                hint_text = is_en ? L"No items match your search." : ZhUiC(L"未找到匹配项");
            }
            hint_glyph = FluentIconGlyph::Search;
        } else if (snapshot_) {
            if (snapshot_->is_portable_device_root) {
                hint_text = is_en
                    ? L"This folder is empty. Unlock the device and enable File Transfer (MTP)."
                    : ZhUiC(L"此文件夹为空（请在设备上解锁并开启“传输文件 / MTP”）");
                hint_glyph = FluentIconGlyph::UsbDrive;
            } else if (shell_view::IsUncHostRootPath(snapshot_->folder_path)) {
                hint_text = is_en
                    ? L"No shared folders are available on this host."
                    : ZhUiC(L"此主机上没有可用的共享文件夹");
                hint_glyph = FluentIconGlyph::NetworkGlobe;
            } else {
                hint_text = is_en ? L"This folder is empty." : ZhUiC(L"此文件夹为空");
                hint_glyph = FluentIconGlyph::FolderOpen;
            }
        }

        if (!hint_text.empty() && local.Width() > 64.0f && local.Height() > 80.0f) {
            const float center_y = (btn_request_admin_ && btn_request_admin_->IsVisible())
                ? (local.Height() * 0.5f - 28.0f)
                : (local.Height() * 0.5f);
            const RectF glyph_rc = RectF::FromXYWH(
                local.Center().x - 24.0f,
                center_y - 44.0f,
                48.0f,
                40.0f);
            ctx.brushes->DrawIconGlyph(ctx.dc, hint_glyph, glyph_rc, glyph_role, 34.0f);

            const float box_w = (std::min)(440.0f, local.Width() - 32.0f);
            auto layout = ctx.brushes->CreateTextLayout(
                hint_text,
                TextFormatRole::Body,
                box_w,
                32.0f,
                true);
            if (layout) {
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                if (auto* sec = ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F((local.Width() - box_w) * 0.5f, center_y + 2.0f),
                        layout.Get(),
                        sec,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }
    }
}

void FileListViewport::PaintDetailsHeaderBar(const ui::PaintContext& ctx) {
    const RectF local = GetLocalBounds();
    const RectF hdr_rect = RectF::FromXYWH(0.0f, 0.0f, local.Width(), kDetailsHeaderHeightDip);
    if (!ctx.clip_rect_dip.IsEmpty()) {
        const RectF win_bounds = GetWindowBounds();
        const RectF hdr_win = hdr_rect.Offset(win_bounds.left, win_bounds.top);
        if (!hdr_win.Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip)) {
            return;
        }
    }

    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    if (auto* surf = ctx.brushes->GetOrCreateSolidBrush(surf_pal.details_header)) {
        ctx.dc->FillRectangle(
            D2D1::RectF(hdr_rect.left, hdr_rect.top, hdr_rect.right, hdr_rect.bottom),
            surf);
    }
    if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
        ctx.dc->DrawLine(
            D2D1::Point2F(hdr_rect.left, hdr_rect.bottom - 0.5f),
            D2D1::Point2F(hdr_rect.right, hdr_rect.bottom - 0.5f),
            border,
            1.0f);
    }

    const bool use_date_added = ShouldUseDateAddedColumn(snapshot_.get());
    const auto col_kinds = GetActiveColumns();
    const size_t col_count = GetActiveColumnCount();
    const auto col_widths = GetColumnWidthsArray();
    const bool is_relevance_order =
        snapshot_ != nullptr && snapshot_->is_search_result && snapshot_->search_using_relevance_order;
    const shell_view::ShellSortField active_sort =
        snapshot_ ? snapshot_->sort_field : shell_view::ShellSortField::Name;
    const bool sort_asc = snapshot_ ? snapshot_->sort_ascending : true;

    float x = -horizontal_scroll_dip_;
    for (size_t i = 0; i < col_count; ++i) {
        const FileListDetailsColumnKind col_kind = col_kinds[i];
        const bool is_size_col = (col_kind == FileListDetailsColumnKind::Size);
        const float w = col_widths[i];
        const RectF col_rc = RectF::FromXYWH(x, 0.0f, w, kDetailsHeaderHeightDip);
        x += w;

        if (col_rc.right < -kColumnDividerHitRadiusDip || col_rc.left > local.Width() + kColumnDividerHitRadiusDip) {
            continue;
        }

        if (hovered_header_col_.has_value() && *hovered_header_col_ == i &&
            !hovered_divider_col_.has_value() && !dragging_divider_col_.has_value()) {
            if (auto* hov = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(col_rc.left + 2.0f, col_rc.top + 3.0f, col_rc.right - 2.0f, col_rc.bottom - 3.0f),
                        4.0f,
                        4.0f),
                    hov);
            }
        }

        const bool is_sorted_col =
            !is_relevance_order && (ColumnKindToSortField(col_kind, use_date_added) == active_sort);
        const float text_pad_left = (i == 0)
            ? (show_item_checkboxes_
                   ? (ui::kDetailsHeaderCheckBoxLeftDip + ui::kDetailsItemCheckBoxSizeDip + 6.0f)
                   : 24.0f)
            : 8.0f;
        const float text_max_w = (std::max)(0.0f, w - text_pad_left - (is_sorted_col ? 22.0f : 8.0f));

        if (i == 0 && show_item_checkboxes_ && w >= 36.0f) {
            const size_t total_vis = snapshot_ ? snapshot_->GetVisibleCount() : 0;
            ui::ItemCheckBoxState hdr_cb_state = ui::ItemCheckBoxState::Unchecked;
            if (total_vis > 0 && !selected_id_hashes_.empty()) {
                hdr_cb_state = (selected_id_hashes_.size() >= total_vis)
                    ? ui::ItemCheckBoxState::Checked
                    : ui::ItemCheckBoxState::Indeterminate;
            }
            ui::DrawItemCheckBox(
                ctx,
                GetHeaderSelectAllCheckboxRectDip(),
                hdr_cb_state,
                hovered_header_checkbox_,
                (total_vis > 0) ? 1.0f : 0.45f);
        }

        if (text_max_w > 4.0f) {
            auto* hdr_fmt = ctx.brushes->GetOrCreateTextFormat(
                L"Segoe UI Variable Text",
                12.0f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP);
            auto layout = ctx.brushes->GetOrCreateTextLayout(
                Tr(GetColumnHeaderTitleId(col_kind, use_date_added)),
                hdr_fmt,
                text_max_w,
                kDetailsHeaderHeightDip,
                true);
            if (layout) {
                const ThemeBrushRole title_role =
                    is_sorted_col ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary;
                if (auto* fg = ctx.brushes->GetBrush(title_role)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(col_rc.left + text_pad_left, 0.0f),
                        layout.Get(),
                        fg,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }

        if (is_sorted_col) {
            const RectF sort_icon_rc = RectF::FromXYWH(col_rc.right - 20.0f, 0.0f, 16.0f, kDetailsHeaderHeightDip);
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                sort_asc ? FluentIconGlyph::ChevronUp : FluentIconGlyph::ChevronDown,
                sort_icon_rc,
                ThemeBrushRole::AccentTextFill,
                10.5f);
        }

        // Column divider tick & interactive resize handle highlight (including "Size" right boundary)
        const bool is_div_active =
            (dragging_divider_col_.has_value() && *dragging_divider_col_ == i) ||
            (hovered_divider_col_.has_value() && *hovered_divider_col_ == i);
        const float div_x = std::clamp(col_rc.right, 0.5f, (std::max)(0.5f, local.Width() - 0.5f));
        if (is_div_active) {
            if (auto* accent = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(div_x, 4.0f),
                    D2D1::Point2F(div_x, kDetailsHeaderHeightDip - 4.0f),
                    accent,
                    1.5f);
            }
            if (dragging_divider_col_.has_value() && *dragging_divider_col_ == i) {
                const ColorRgba guide_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent).WithAlpha(0.32f);
                if (auto* guide_br = ctx.brushes->GetOrCreateSolidBrush(guide_col)) {
                    ctx.dc->DrawLine(
                        D2D1::Point2F(div_x, kDetailsHeaderHeightDip),
                        D2D1::Point2F(div_x, local.Height()),
                        guide_br,
                        1.0f);
                }
            }
        } else if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
            const float tick_h = is_size_col ? 18.0f : 14.0f;
            const float tick_top = (kDetailsHeaderHeightDip - tick_h) * 0.5f;
            ctx.dc->DrawLine(
                D2D1::Point2F(div_x, tick_top),
                D2D1::Point2F(div_x, tick_top + tick_h),
                border,
                1.0f);
        }
    }
}

void FileListViewport::PaintStorageTileItem(
    const ui::PaintContext& ctx,
    const DirectoryEntry& entry,
    ID2D1Bitmap1* icon_bmp,
    const RectF& item_local_rect_dip,
    ui::WidgetStateFlags item_state) {
    if (!ctx.IsValid() || item_local_rect_dip.IsEmpty()) {
        return;
    }

    const RectF card_rc = item_local_rect_dip;
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    const bool is_glass_mode = surf_pal.is_glass_mode;
    const ColorRgba txt_pri_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark_theme = (txt_pri_col.r > 0.5f);
    const bool pane_focused = IsFocused();
    const bool is_sel = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Selected);
    const bool is_hov = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Hovered);

    const ColorRgba accent_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
    const ColorRgba inactive_tint_col = ctx.brushes->GetBrushColor(
        is_dark_theme ? ThemeBrushRole::AccentLight : ThemeBrushRole::Accent);

    auto resolve_card_fill_brush = [&]() -> ID2D1Brush* {
        if (is_glass_mode) {
            ColorRgba base = is_dark_theme
                ? ColorRgba{1.0f, 1.0f, 1.0f, is_hov ? 0.112f : 0.068f}
                : ColorRgba{1.0f, 1.0f, 1.0f, is_hov ? 0.78f : 0.62f};
            if (is_sel) {
                if (pane_focused) {
                    const float mix = is_hov ? 0.20f : 0.14f;
                    base = ColorRgba{
                        LerpFloat(base.r, accent_col.r, mix),
                        LerpFloat(base.g, accent_col.g, mix),
                        LerpFloat(base.b, accent_col.b, mix),
                        is_dark_theme ? (is_hov ? 0.20f : 0.16f) : (is_hov ? 0.82f : 0.72f),
                    };
                } else if (is_dark_theme) {
                    const float mix = is_hov ? 0.18f : 0.14f;
                    base = ColorRgba{
                        LerpFloat(base.r, inactive_tint_col.r, mix),
                        LerpFloat(base.g, inactive_tint_col.g, mix),
                        LerpFloat(base.b, inactive_tint_col.b, mix),
                        is_hov ? 0.205f : 0.165f,
                    };
                } else {
                    const ColorRgba slate_target{
                        LerpFloat(0.18f, accent_col.r, 0.30f),
                        LerpFloat(0.18f, accent_col.g, 0.30f),
                        LerpFloat(0.22f, accent_col.b, 0.30f),
                        1.0f,
                    };
                    const float mix = is_hov ? 0.20f : 0.15f;
                    base = ColorRgba{
                        LerpFloat(base.r, slate_target.r, mix),
                        LerpFloat(base.g, slate_target.g, mix),
                        LerpFloat(base.b, slate_target.b, mix),
                        is_hov ? 0.84f : 0.76f,
                    };
                }
            }
            return ctx.brushes->GetOrCreateSolidBrush(base);
        }

        ColorRgba base = is_dark_theme
            ? ColorRgba::FromHex(is_hov ? "#2D2D32" : "#242428")
            : ColorRgba::FromHex(is_hov ? "#EEF0F4" : "#F7F8FA");
        if (is_sel) {
            if (pane_focused) {
                const float mix = is_dark_theme ? (is_hov ? 0.24f : 0.18f) : (is_hov ? 0.17f : 0.12f);
                base = ColorRgba{
                    LerpFloat(base.r, accent_col.r, mix),
                    LerpFloat(base.g, accent_col.g, mix),
                    LerpFloat(base.b, accent_col.b, mix),
                    1.0f,
                };
            } else {
                const ColorRgba anchor = is_dark_theme
                    ? ColorRgba::FromHex(is_hov ? "#3E4148" : "#36383E")
                    : ColorRgba::FromHex(is_hov ? "#D2D7DF" : "#DCE0E6");
                const float mix = is_dark_theme ? 0.12f : 0.14f;
                base = ColorRgba{
                    LerpFloat(anchor.r, inactive_tint_col.r, mix),
                    LerpFloat(anchor.g, inactive_tint_col.g, mix),
                    LerpFloat(anchor.b, inactive_tint_col.b, mix),
                    1.0f,
                };
            }
        }
        return ctx.brushes->GetOrCreateSolidBrush(base);
    };

    const D2D1_RECT_F card_d2d_rc = D2D1::RectF(card_rc.left, card_rc.top, card_rc.right, card_rc.bottom);
    if (ID2D1Brush* bg_brush = resolve_card_fill_brush()) {
        ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(card_d2d_rc, 9.0f, 9.0f), bg_brush);
    }

    if (is_sel && pane_focused) {
        if (ID2D1Brush* border_brush = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
            const D2D1_ROUNDED_RECT stroke_rr = D2D1::RoundedRect(
                D2D1::RectF(card_rc.left + 0.5f, card_rc.top + 0.5f, card_rc.right - 0.5f, card_rc.bottom - 0.5f),
                8.5f,
                8.5f);
            ctx.dc->DrawRoundedRectangle(stroke_rr, border_brush, 1.5f);
        }
    }

    // Crisp 48x48 DIP storage icon (matches ThisPcDrivesView)
    const RectF icon_rc = RectF::FromXYWH(
        card_rc.left + 14.0f,
        card_rc.top + (card_rc.Height() - 48.0f) * 0.5f,
        48.0f,
        48.0f);
    if (icon_bmp != nullptr && !(icon_pipeline_ && icon_pipeline_->IsPlaceholderBitmap(icon_bmp))) {
        const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
        const D2D1_SIZE_F bmp_sz = icon_bmp->GetSize();
        const bool is_square_bmp = (bmp_px.width == bmp_px.height);
        const RectF draw_rc = is_square_bmp
                                  ? ui::LayoutEngine::SnapRectSizePreservingToPixels(icon_rc, ctx.dpi)
                                  : ui::LayoutEngine::FitBitmapRectInSlot(
                                        icon_rc, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Center, ctx.dpi);
        const uint32_t dest_w_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
        const uint32_t dest_h_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
        const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
        const D2D1_RECT_F d2d_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
        ctx.dc->DrawBitmap(
            icon_bmp,
            &d2d_rc,
            1.0f,
            exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                       : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
            nullptr);
    } else {
        const FluentIconGlyph fallback = entry.is_removable_storage
            ? FluentIconGlyph::UsbDrive
            : FluentIconGlyph::HardDrive;
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            fallback,
            icon_rc,
            ThemeBrushRole::AccentTextFill,
            40.0f);
    }

    const float text_left = icon_rc.right + 13.0f;
    const float text_w = (std::max)(0.0f, card_rc.right - 16.0f - text_left);
    if (text_w <= 4.0f) {
        return;
    }

    const bool show_capacity_bar = entry.storage_total_bytes > 0;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::wstring secondary_text;
    float used_ratio = 0.0f;
    bool is_low_space_danger = false;
    if (show_capacity_bar) {
        const uint64_t clamped_free = (std::min)(entry.storage_free_bytes, entry.storage_total_bytes);
        const double free_ratio =
            static_cast<double>(clamped_free) / static_cast<double>(entry.storage_total_bytes);
        used_ratio = static_cast<float>(std::clamp(1.0 - free_ratio, 0.0, 1.0));
        is_low_space_danger = (free_ratio < 0.10);
        const std::wstring free_s = FormatStorageTileBytesUnit(clamped_free);
        const std::wstring total_s = FormatStorageTileBytesUnit(entry.storage_total_bytes);
        secondary_text = is_en
            ? (free_s + L" free of " + total_s)
            : (free_s + std::wstring(ZhUiC(L" 可用，共 ")) + total_s);
    } else if (!entry.type_name.empty()) {
        secondary_text = std::wstring(entry.type_name);
    }

    const bool has_secondary_text = !secondary_text.empty();
    const float title_y = show_capacity_bar
                              ? (card_rc.top + 13.0f)
                              : (has_secondary_text
                                     ? (card_rc.top + 22.0f)
                                     : (card_rc.top + (card_rc.Height() - 20.0f) * 0.5f));

    if (auto title_layout = ctx.brushes->GetOrCreateTextLayout(
            entry.display_name,
            TextFormatRole::Body,
            text_w,
            20.0f,
            true)) {
        ctx.dc->DrawTextLayout(
            D2D1::Point2F(text_left, title_y),
            title_layout.Get(),
            ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }

    if (show_capacity_bar) {
        const RectF bar_track_rc = RectF::FromXYWH(
            text_left,
            card_rc.top + 40.0f,
            text_w,
            5.0f);
        const ColorRgba track_col = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.13f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.105f};
        if (auto* track_b = ctx.brushes->GetOrCreateSolidBrush(track_col)) {
            const D2D1_RECT_F track_d2d =
                D2D1::RectF(bar_track_rc.left, bar_track_rc.top, bar_track_rc.right, bar_track_rc.bottom);
            ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(track_d2d, 2.5f, 2.5f), track_b);
        }

        if (used_ratio > 0.0f) {
            const float fill_w = (std::max)(5.0f, bar_track_rc.Width() * used_ratio);
            const ThemeBrushRole fill_role = is_low_space_danger
                                                 ? ThemeBrushRole::Danger
                                                 : ThemeBrushRole::Accent;
            if (auto* fill_b = ctx.brushes->GetBrush(fill_role)) {
                const D2D1_RECT_F fill_d2d = D2D1::RectF(
                    bar_track_rc.left,
                    bar_track_rc.top,
                    (std::min)(bar_track_rc.right, bar_track_rc.left + fill_w),
                    bar_track_rc.bottom);
                ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(fill_d2d, 2.5f, 2.5f), fill_b);
            }
        }
    }

    if (has_secondary_text) {
        const float secondary_y = show_capacity_bar ? (card_rc.top + 52.0f) : (card_rc.top + 44.0f);
        if (auto cap_layout = ctx.brushes->GetOrCreateTextLayout(
                secondary_text,
                TextFormatRole::Caption,
                text_w,
                18.0f,
                true)) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(text_left, secondary_y),
                cap_layout.Get(),
                ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }
}

void FileListViewport::PaintListOrGridItem(
    const ui::PaintContext& ctx,
    size_t display_index,
    const RectF& item_local_rect_dip,
    ui::WidgetStateFlags item_state) {
    if (!snapshot_ || display_index >= snapshot_->GetVisibleCount()) {
        return;
    }

    const DirectoryEntry& entry = snapshot_->GetSortedEntry(display_index);

    // Viewport-only asynchronous icon/thumbnail request
    last_paint_dpi_ = ctx.dpi;
    ID2D1Bitmap1* icon_bmp = nullptr;
    if (icon_pipeline_ != nullptr) {
        const bool fast_scrolling = (viewport_ != nullptr && viewport_->IsFastSmoothScrolling());
        const bool can_cache_key = (entry.kind != shell_view::ShellItemKind::VirtualRecycleBin);
        bool resolved_from_key_cache = false;

        if (can_cache_key) {
            if (auto it = icon_key_cache_.find(entry.id_hash); it != icon_key_cache_.end()) {
                const CachedIconKeySlot& slot = it->second;
                if (slot.pure_shared_type) {
                    icon_bmp = icon_pipeline_->FindCachedTexture(slot.fallback_type_key);
                    resolved_from_key_cache = (icon_bmp != nullptr);
                } else {
                    icon_bmp = icon_pipeline_->FindCachedTexture(slot.primary_key);
                    if (icon_bmp != nullptr) {
                        resolved_from_key_cache = true;
                    } else if (fast_scrolling && slot.fallback_type_key != 0) {
                        icon_bmp = icon_pipeline_->FindCachedTexture(slot.fallback_type_key);
                        if (icon_bmp != nullptr) {
                            deferred_icon_fetch_during_scroll_ = true;
                            resolved_from_key_cache = true;
                        }
                    }
                }
            }
        }

        if (!resolved_from_key_cache) {
            shell_view::IconExtractionRequest req = BuildIconExtractionRequest(entry, ctx.dpi);

            // Cancel stale off-screen icon/thumbnail decodes when user jumps > 2 viewport heights
            // outside of an active smooth-scroll animation (during smooth scroll,
            // PrefetchIconsForScrollTarget owns the landing window and cancellation token so
            // mid-flight paints never cancel the landing prefetch!).
            if (viewport_ && icon_cancel_gen_) {
                if (!viewport_->IsSmoothScrolling()) {
                    const float cur_scroll_y = viewport_->GetScrollOffsetY();
                    const float vp_h = (std::max)(200.0f, viewport_->GetViewportContentLocalRect().Height());
                    if (std::abs(cur_scroll_y - last_icon_window_scroll_y_dip_) > vp_h * 2.0f) {
                        icon_cancel_gen_->fetch_add(1, std::memory_order_acq_rel);
                        last_icon_window_scroll_y_dip_ = cur_scroll_y;
                    }
                }
                req.cancel_token = icon_cancel_gen_;
                req.cancel_generation = icon_cancel_gen_->load(std::memory_order_acquire);
            }

            const auto alive = alive_token_;
            const uint64_t snap_gen = snapshot_->generation_id;
            if (fast_scrolling) {
                bool needs_async = false;
                icon_bmp = icon_pipeline_->TryGetCachedOrFastTypeIcon(
                    req,
                    core::TextureCacheTier::DynamicLru,
                    &needs_async);
                if (needs_async) {
                    deferred_icon_fetch_during_scroll_ = true;
                }
            } else {
                icon_bmp = icon_pipeline_->RequestIconAsync(
                    req,
                    core::TextureCacheTier::DynamicLru,
                    [this, alive, snap_gen, display_index](uint64_t, ID2D1Bitmap1*) {
                        if (!alive || !alive->load(std::memory_order_acquire) || !snapshot_ || !viewport_) {
                            return;
                        }
                        if (snapshot_->generation_id != snap_gen) {
                            return;
                        }
                        const ui::VisibleIndexRange vis = viewport_->ComputeVisibleIndexRange();
                        if (display_index >= vis.first_index && display_index < vis.end_index) {
                            RequestCoalescedIconRepaint();
                        }
                    });
            }

            if (can_cache_key) {
                if (icon_key_cache_.size() >= 2048u) {
                    icon_key_cache_.clear();
                }
                CachedIconKeySlot slot{};
                slot.pure_shared_type = shell_view::IconExtractionPipeline::CanUsePureSharedTypeIcon(req);
                slot.fallback_type_key = shell_view::IconExtractionPipeline::ComputeSharedTypeIconKey(req);
                slot.primary_key = slot.pure_shared_type
                                       ? slot.fallback_type_key
                                       : icon_pipeline_->ComputeRequestKey(req);
                icon_key_cache_[entry.id_hash] = slot;
            }
        }
    }

    const FluentIconGlyph fallback_glyph = entry.is_directory
        ? FluentIconGlyph::Folder
        : FluentIconGlyph::Document;

    const bool is_being_renamed =
        rename_controller_.IsRenaming() &&
        shell_view::ArePathsEqualCaseAware(
            rename_controller_.GetActiveTarget().full_path_or_id,
            entry.full_path);

    // ------------------------------------------------------------------------
    // Portable Device Root: Unified Win11 Storage Capacity Cards (matches This PC)
    // ------------------------------------------------------------------------
    if (IsStorageTilesView()) {
        PaintStorageTileItem(ctx, entry, icon_bmp, item_local_rect_dip, item_state);
        return;
    }

    // ------------------------------------------------------------------------
    // Grid Modes (Medium / Large / ExtraLarge Icons)
    // ------------------------------------------------------------------------
    if (view_mode_ != FileExplorerViewMode::Details) {
        const float icon_sz = shell_view::GetIconTierBaseDip(MapViewModeToIconTier(view_mode_));
        const bool has_search_hl = !is_being_renamed && HasAnySearchHighlight(entry);
        ui::IconLabelRenderParams params{};
        params.cell_bounds_dip = item_local_rect_dip;
        params.icon_bitmap = icon_bmp;
        params.fallback_glyph = fallback_glyph;
        params.show_shortcut_arrow = (entry.is_shortcut || entry.is_reparse_point) && icon_bmp == nullptr;
        params.label_text = (is_being_renamed || has_search_hl)
                                ? std::wstring_view{}
                                : std::wstring_view{entry.display_name};
        params.state_flags = is_being_renamed
                                 ? (item_state & ~(ui::WidgetStateFlags::Selected |
                                                   ui::WidgetStateFlags::Hovered |
                                                   ui::WidgetStateFlags::Focused |
                                                   ui::WidgetStateFlags::Pressed))
                                 : item_state;
        params.draw_desktop_text_shadow = false;
        params.icon_size_dip = icon_sz;
        params.corner_radius_dip = 5.0f;
        const bool is_drop_target =
            drop_highlighted_index_.has_value() && *drop_highlighted_index_ == display_index;
        params.collapsed_max_lines = 2;
        params.pre_resolved_text_format = frame_grid_label_format_;
        params.selection_inactive = !IsFocused() && !is_drop_target;
        (void)ui::Widget::DrawExpandableIconLabelCell(ctx, params);

        if (has_search_hl) {
            const float content_opacity =
                ui::HasWidgetState(item_state, ui::WidgetStateFlags::CutGhost) ? 0.5f : 1.0f;
            const RectF text_rc = RectF::FromXYWH(
                item_local_rect_dip.left + 4.0f,
                item_local_rect_dip.top + icon_sz + 8.0f,
                (std::max)(8.0f, item_local_rect_dip.Width() - 8.0f),
                (std::max)(18.0f, item_local_rect_dip.Height() - icon_sz - 10.0f));
            if (auto* base_fmt = ctx.brushes->GetTextFormat(TextFormatRole::Caption)) {
                auto grid_layout = ctx.brushes->CreateTextLayout(
                    entry.display_name,
                    base_fmt,
                    text_rc.Width(),
                    text_rc.Height(),
                    true);
                if (grid_layout) {
                    (void)grid_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                    (void)grid_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    (void)grid_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                    ApplySearchHighlightToLayout(
                        grid_layout.Get(),
                        entry,
                        ctx.brushes,
                        content_opacity);
                    ColorRgba txt_color = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
                    txt_color.a *= content_opacity;
                    if (auto* fg = ctx.brushes->GetOrCreateSolidBrush(txt_color)) {
                        core::PushPixelSnappedClip(ctx.dc, text_rc, ctx.scale_factor);
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(text_rc.left, text_rc.top),
                            grid_layout.Get(),
                            fg,
                            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                        ctx.dc->PopAxisAlignedClip();
                    }
                }
            }
        }

        if (show_item_checkboxes_ && !is_being_renamed) {
            const bool is_sel = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Selected);
            const bool is_hov = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Hovered);
            if (is_sel || is_hov || is_tablet_posture_) {
                const bool cb_hov =
                    hovered_checkbox_index_.has_value() && *hovered_checkbox_index_ == display_index;
                const float cb_opacity =
                    ui::HasWidgetState(item_state, ui::WidgetStateFlags::CutGhost) ? 0.5f : 1.0f;
                ui::DrawItemCheckBox(
                    ctx,
                    GetItemCheckboxVisualRectDip(item_local_rect_dip),
                    is_sel ? ui::ItemCheckBoxState::Checked : ui::ItemCheckBoxState::Unchecked,
                    cb_hov,
                    cb_opacity);
            }
        }
        return;
    }

    // ------------------------------------------------------------------------
    // Details Mode (4-Column Layout: Name, Date Modified, Type, Size)
    // ------------------------------------------------------------------------
    const bool is_selected = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Selected);
    const bool is_hovered = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Hovered);
    const bool is_focused = ui::HasWidgetState(item_state, ui::WidgetStateFlags::Focused);
    const bool is_ghost = ui::HasWidgetState(item_state, ui::WidgetStateFlags::CutGhost);

    // Clamp the row plate right boundary to the right edge of the "Size" column so the space
    // to the right of "Size" visually and interactively remains blank folder area.
    const float size_col_right_dip = item_local_rect_dip.left + GetDetailsContentRightEdgeDip();
    RectF bounded_row_rect = item_local_rect_dip;
    bounded_row_rect.right = (std::min)(bounded_row_rect.right, size_col_right_dip);
    const RectF row_plate = bounded_row_rect.Deflate(ThicknessF{4.0f, 1.0f, 4.0f, 1.0f});
    if (row_plate.Width() > 2.0f && row_plate.Height() > 2.0f) {
        if ((is_selected || is_hovered) && !is_being_renamed) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(row_plate.left, row_plate.top, row_plate.right, row_plate.bottom),
                5.0f,
                5.0f);
            if (is_selected) {
                const bool is_drop_target =
                    drop_highlighted_index_.has_value() && *drop_highlighted_index_ == display_index;
                const bool pane_focused = IsFocused() || is_drop_target;
                const ColorRgba txt_pri = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
                const bool is_dark = (txt_pri.r > 0.5f);
                if (pane_focused) {
                    const ColorRgba accent_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                    const float fill_alpha = is_hovered
                        ? (is_dark ? 0.30f : 0.22f)
                        : (is_dark ? 0.24f : 0.16f);
                    if (auto* sel_b = ctx.brushes->GetOrCreateSolidBrush(accent_col.WithAlpha(fill_alpha))) {
                        ctx.dc->FillRoundedRectangle(rr, sel_b);
                    }
                    if (!is_focused && selected_id_hashes_.size() <= 1) {
                        if (auto* sel_border = ctx.brushes->GetOrCreateSolidBrush(
                                accent_col.WithAlpha(is_dark ? 0.42f : 0.34f))) {
                            const D2D1_ROUNDED_RECT rr_s = D2D1::RoundedRect(
                                D2D1::RectF(row_plate.left + 0.5f, row_plate.top + 0.5f, row_plate.right - 0.5f, row_plate.bottom - 0.5f),
                                4.5f,
                                4.5f);
                            ctx.dc->DrawRoundedRectangle(rr_s, sel_border, 1.0f);
                        }
                    }
                } else {
                    const ColorRgba inactive_col = ui::Widget::ResolveInactiveSelectionFill(ctx.brushes, is_hovered);
                    if (auto* sel_b = ctx.brushes->GetOrCreateSolidBrush(inactive_col)) {
                        ctx.dc->FillRoundedRectangle(rr, sel_b);
                    }
                }
            } else if (auto* hov_b = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                ctx.dc->FillRoundedRectangle(rr, hov_b);
            }
        }
        if (is_focused && !is_being_renamed) {
            if (auto* focus_b = ctx.brushes->GetBrush(ThemeBrushRole::BorderFocus)) {
                const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                    D2D1::RectF(row_plate.left + 0.5f, row_plate.top + 0.5f, row_plate.right - 0.5f, row_plate.bottom - 0.5f),
                    4.5f,
                    4.5f);
                ctx.dc->DrawRoundedRectangle(rr, focus_b, 1.0f);
            }
        }
    }

    const float content_opacity = is_ghost ? 0.5f : 1.0f;
    const auto col_widths = GetColumnWidthsArray();
    float col_x = item_local_rect_dip.left - horizontal_scroll_dip_;

    // Column 0: [Optional Checkbox] + Icon + Display Name
    {
        const float col0_w = col_widths[0];
        if (show_item_checkboxes_ && col0_w >= 24.0f &&
            (is_selected || is_hovered || is_tablet_posture_)) {
            const bool cb_hov =
                hovered_checkbox_index_.has_value() && *hovered_checkbox_index_ == display_index;
            ui::DrawItemCheckBox(
                ctx,
                GetItemCheckboxVisualRectDip(item_local_rect_dip),
                is_selected ? ui::ItemCheckBoxState::Checked : ui::ItemCheckBoxState::Unchecked,
                cb_hov,
                content_opacity);
        }

        const RectF icon_rc = RectF::FromXYWH(
            col_x + GetDetailsIconLeftOffsetDip(),
            item_local_rect_dip.top + (item_local_rect_dip.Height() - kDetailsRowIconSizeDip) * 0.5f,
            kDetailsRowIconSizeDip,
            kDetailsRowIconSizeDip);

        if (icon_bmp != nullptr) {
            const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
            const D2D1_SIZE_F bmp_sz = icon_bmp->GetSize();
            const bool is_square_bmp = (bmp_px.width == bmp_px.height);
            const RectF draw_rc = is_square_bmp
                                      ? ui::LayoutEngine::SnapRectSizePreservingToPixels(icon_rc, ctx.dpi)
                                      : ui::LayoutEngine::FitBitmapRectInSlot(
                                            icon_rc, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Center, ctx.dpi);
            const uint32_t dest_w_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
            const uint32_t dest_h_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
            const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
            const D2D1_RECT_F d2d_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
            ctx.dc->DrawBitmap(
                icon_bmp,
                &d2d_rc,
                content_opacity,
                exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                           : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
                nullptr);
        } else {
            const ColorRgba txt_pri = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
            const bool is_dark = (txt_pri.r > 0.5f);
            ID2D1Brush* fb_brush = entry.is_directory
                ? ctx.brushes->GetOrCreateSolidBrush(
                      (is_dark ? ColorRgba::FromHex("#F5BA45") : ColorRgba::FromHex("#D9961A"))
                          .WithAlpha(content_opacity))
                : ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary);
            if (fb_brush != nullptr) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    fallback_glyph,
                    icon_rc,
                    fb_brush,
                    16.0f);
            }
        }

        const float name_left = col_x + GetDetailsTextLeftOffsetDip();
        const float name_w = (std::max)(0.0f, (col_x + col0_w) - name_left - 8.0f);
        if (name_w > 4.0f && !is_being_renamed) {
            const bool has_highlight = HasAnySearchHighlight(entry);
            auto layout = has_highlight
                ? ctx.brushes->CreateTextLayout(
                      entry.display_name,
                      TextFormatRole::Body,
                      name_w,
                      item_local_rect_dip.Height(),
                      true)
                : ctx.brushes->GetOrCreateTextLayout(
                      entry.display_name,
                      TextFormatRole::Body,
                      name_w,
                      item_local_rect_dip.Height(),
                      true);
            if (layout) {
                if (has_highlight) {
                    ApplySearchHighlightToLayout(
                        layout.Get(),
                        entry,
                        ctx.brushes,
                        content_opacity);
                }
                ColorRgba txt_color = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
                txt_color.a *= content_opacity;
                if (auto* fg = ctx.brushes->GetOrCreateSolidBrush(txt_color)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(name_left, item_local_rect_dip.top),
                        layout.Get(),
                        fg,
                        core::BrushAndFontCache::ResolveDrawTextOptions(entry.display_name));
                }
            }
        }
        col_x += col0_w;
    }

    // Dynamic secondary columns: [CloudStatus], [Location], Date, Type, Size
    ColorRgba sec_color = ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
    sec_color.a *= content_opacity;
    ID2D1SolidColorBrush* sec_brush = ctx.brushes->GetOrCreateSolidBrush(sec_color);
    IDWriteTextFormat* trailing_caption_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        12.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_TRAILING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    const bool use_date_added = ShouldUseDateAddedColumn(snapshot_.get());
    const auto col_kinds = GetActiveColumns();
    const size_t col_count = GetActiveColumnCount();
    for (size_t c = 1; c < col_count; ++c) {
        const FileListDetailsColumnKind col_kind = col_kinds[c];
        const float cw = col_widths[c];
        if (col_kind == FileListDetailsColumnKind::CloudStatus) {
            if (cw >= 16.0f && entry.cloud_sync_state != shell_view::CloudSyncState::None) {
                const RectF status_rc = RectF::FromXYWH(
                    col_x, item_local_rect_dip.top, cw, item_local_rect_dip.Height());
                DrawCloudStatusColumnIcon(ctx, entry.cloud_sync_state, status_rc, content_opacity);
            }
            col_x += cw;
            continue;
        }
        const std::wstring_view col_text = GetEntryColumnText(entry, col_kind, use_date_added);
        if (!col_text.empty() && cw > 16.0f && sec_brush != nullptr) {
            auto layout = (col_kind == FileListDetailsColumnKind::Size && trailing_caption_fmt != nullptr)
                ? ctx.brushes->GetOrCreateTextLayout(
                      col_text,
                      trailing_caption_fmt,
                      cw - 16.0f,
                      item_local_rect_dip.Height(),
                      true)
                : ctx.brushes->GetOrCreateTextLayout(
                      col_text,
                      TextFormatRole::Caption,
                      cw - 16.0f,
                      item_local_rect_dip.Height(),
                      true);
            if (layout) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(col_x + 8.0f, item_local_rect_dip.top),
                    layout.Get(),
                    sec_brush,
                    core::BrushAndFontCache::ResolveDrawTextOptions(col_text));
            }
        }
        col_x += cw;
    }
}

// ============================================================================
// Conflict-Free Hit Zone Arbitration
// ============================================================================

bool FileListViewport::ShouldStartOleDragOnItem(
    size_t display_index,
    PointF local_item_pos_dip) const {
    if (!snapshot_ || display_index >= snapshot_->GetVisibleCount()) {
        return false;
    }
    const DirectoryEntry& entry = snapshot_->GetSortedEntry(display_index);
    const bool already_selected = selected_id_hashes_.contains(entry.id_hash);

    if (show_item_checkboxes_ && !IsStorageTilesView() && viewport_) {
        const RectF item_rc = viewport_->GetItemViewportLocalRect(display_index);
        if (!item_rc.IsEmpty()) {
            const PointF vp_pt{item_rc.left + local_item_pos_dip.x, item_rc.top + local_item_pos_dip.y};
            if (GetItemCheckboxHitRectDip(item_rc).Contains(vp_pt)) {
                return false;
            }
        }
    }

    if (!IsEffectiveDetailsView()) {
        return true;
    }

    // Exact DirectWrite pixel width of [Icon + Filename Text] on the clicked row!
    // Leftmost 8 DIP margin and any area right of the "Size" column ALWAYS start MarqueeSelection.
    if (local_item_pos_dip.x < (std::max)(
            ui::MarqueeSelectionBox::kDetailsLeftMarqueeMarginDip,
            GetDetailsIconLeftOffsetDip() - horizontal_scroll_dip_) ||
        local_item_pos_dip.x > GetDetailsContentRightEdgeDip()) {
        return false;
    }
    if (already_selected) {
        return true;
    }

    float exact_text_w = 0.0f;
    if (brush_cache_ != nullptr && !entry.display_name.empty()) {
        if (auto layout = brush_cache_->CreateTextLayout(
                entry.display_name,
                TextFormatRole::Body,
                8192.0f,
                kDetailsRowHeightDip,
                false)) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                exact_text_w = std::ceil(tm.widthIncludingTrailingWhitespace);
            }
        }
    }
    if (exact_text_w <= 0.0f) {
        exact_text_w = static_cast<float>(entry.visual_name_weight) * 7.5f;
    }

    const float raw_icon_left_dip = GetDetailsIconLeftOffsetDip();
    const float raw_right_dip = (std::min)(
        columns_.col_name_width_dip - 4.0f,
        GetDetailsTextLeftOffsetDip() + exact_text_w + 4.0f);
    const float scrolled_left_dip = raw_icon_left_dip - horizontal_scroll_dip_;
    const float scrolled_right_dip = raw_right_dip - horizontal_scroll_dip_;

    if (local_item_pos_dip.x < scrolled_left_dip) {
        return false;
    }
    const ui::DetailsRowDragZone zone = ui::MarqueeSelectionBox::ClassifyDetailsRowHitZone(
        local_item_pos_dip.x,
        scrolled_right_dip,
        false);
    return zone == ui::DetailsRowDragZone::OleItemDrag;
}

// ============================================================================
// Header Divider Hit-Testing & Mouse Events
// ============================================================================

ui::Widget* FileListViewport::HitTest(PointF window_pos_dip) {
    if (!IsVisible() || !IsEnabled()) {
        return nullptr;
    }
    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (!ContainsLocalPoint(local_pt)) {
        return nullptr;
    }
    if (IsEffectiveDetailsView() &&
        local_pt.y >= 0.0f &&
        local_pt.y <= kDetailsHeaderHeightDip) {
        return this;
    }
    return Widget::HitTest(window_pos_dip);
}

ui::CursorType FileListViewport::GetCursorAt(PointF local_pos_dip) const noexcept {
    if (dragging_divider_col_.has_value() || HitTestHeaderDividerIndex(local_pos_dip).has_value()) {
        return ui::CursorType::SizeWE;
    }
    return Widget::GetCursorAt(local_pos_dip);
}

// ============================================================================
// Item Checkbox Geometry, Hit-Testing & Selection Toggle
// ============================================================================

float FileListViewport::GetDetailsCheckboxSlotWidthDip() const noexcept {
    return show_item_checkboxes_ ? ui::kDetailsCheckBoxSlotWidthDip : 0.0f;
}

float FileListViewport::GetDetailsIconLeftOffsetDip() const noexcept {
    return ui::MarqueeSelectionBox::kDetailsLeftMarqueeMarginDip + GetDetailsCheckboxSlotWidthDip();
}

float FileListViewport::GetDetailsTextLeftOffsetDip() const noexcept {
    return kDetailsTextLeftOffsetDip + GetDetailsCheckboxSlotWidthDip();
}

RectF FileListViewport::GetHeaderSelectAllCheckboxRectDip() const noexcept {
    const float left = -horizontal_scroll_dip_ + ui::kDetailsHeaderCheckBoxLeftDip;
    const float top = (kDetailsHeaderHeightDip - ui::kDetailsItemCheckBoxSizeDip) * 0.5f;
    return RectF::FromXYWH(left, top, ui::kDetailsItemCheckBoxSizeDip, ui::kDetailsItemCheckBoxSizeDip);
}

bool FileListViewport::HitTestHeaderSelectAllCheckbox(PointF local_pos_dip) const noexcept {
    if (!show_item_checkboxes_ ||
        !IsEffectiveDetailsView() ||
        local_pos_dip.y < 0.0f ||
        local_pos_dip.y > kDetailsHeaderHeightDip) {
        return false;
    }
    const float col_x = -horizontal_scroll_dip_;
    const float col0_right = col_x + columns_.col_name_width_dip;
    const float hit_left = col_x + ui::kDetailsHeaderCheckBoxHitLeftDip;
    const float hit_right = (std::min)(
        col0_right - 2.0f,
        col_x + ui::kDetailsHeaderCheckBoxHitRightDip);
    return hit_right > hit_left && local_pos_dip.x >= hit_left && local_pos_dip.x <= hit_right;
}

RectF FileListViewport::GetItemCheckboxVisualRectDip(const RectF& item_local_rect_dip) const noexcept {
    if (view_mode_ == FileExplorerViewMode::Details) {
        const float col_x = item_local_rect_dip.left - horizontal_scroll_dip_;
        return RectF::FromXYWH(
            col_x + ui::kDetailsCheckBoxLeftDip,
            item_local_rect_dip.top + (item_local_rect_dip.Height() - ui::kDetailsItemCheckBoxSizeDip) * 0.5f,
            ui::kDetailsItemCheckBoxSizeDip,
            ui::kDetailsItemCheckBoxSizeDip);
    }
    return RectF::FromXYWH(
        item_local_rect_dip.left + 4.0f,
        item_local_rect_dip.top + 4.0f,
        ui::kItemCheckBoxSizeDip,
        ui::kItemCheckBoxSizeDip);
}

RectF FileListViewport::GetItemCheckboxHitRectDip(const RectF& item_local_rect_dip) const noexcept {
    if (view_mode_ == FileExplorerViewMode::Details) {
        const float col_x = item_local_rect_dip.left - horizontal_scroll_dip_;
        const float col0_right = col_x + columns_.col_name_width_dip;
        const float hit_left = col_x + ui::kDetailsCheckBoxHitLeftDip;
        const float hit_right = (std::min)(
            col0_right - 2.0f,
            col_x + ui::kDetailsCheckBoxHitRightDip);
        if (hit_right <= hit_left) {
            return {};
        }
        return RectF{hit_left, item_local_rect_dip.top, hit_right, item_local_rect_dip.bottom};
    }
    return RectF::FromXYWH(
        item_local_rect_dip.left + 1.0f,
        item_local_rect_dip.top + 1.0f,
        ui::kItemCheckBoxSizeDip + 6.0f,
        ui::kItemCheckBoxSizeDip + 6.0f);
}

std::optional<size_t> FileListViewport::HitTestItemCheckboxAtViewportPoint(
    PointF viewport_local_pos_dip) const noexcept {
    if (!show_item_checkboxes_ || IsStorageTilesView() || !viewport_ || !snapshot_) {
        return std::nullopt;
    }
    if (viewport_local_pos_dip.y < viewport_->GetHeaderHeight()) {
        return std::nullopt;
    }
    const auto hit_idx = viewport_->HitTestItemAtViewportLocalPoint(viewport_local_pos_dip);
    if (!hit_idx.has_value() || *hit_idx >= snapshot_->GetVisibleCount()) {
        return std::nullopt;
    }
    const RectF item_rc = viewport_->GetItemViewportLocalRect(*hit_idx);
    if (item_rc.IsEmpty()) {
        return std::nullopt;
    }
    if (GetItemCheckboxHitRectDip(item_rc).Contains(viewport_local_pos_dip)) {
        return hit_idx;
    }
    return std::nullopt;
}

void FileListViewport::HandleItemCheckboxClick(size_t display_index, const ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    pending_slow_rename_hash_ = 0;
    pending_slow_rename_down_tick_ms_ = 0;

    if (!snapshot_ || display_index >= snapshot_->GetVisibleCount()) {
        return;
    }
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
    if (!rename_controller_.IsRenaming()) {
        RequestFocus();
    }
    marquee_base_captured_ = false;

    const DirectoryEntry& entry = snapshot_->GetSortedEntry(display_index);
    const bool has_shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const auto prev_focused = focused_display_index_;
    const size_t prev_sel_count = selected_id_hashes_.size();
    const bool is_shift_range = (has_shift && selection_anchor_index_.has_value());

    shift_range_active_ = false;
    if (is_shift_range) {
        InvalidateSelectionSummaryCache();
        const size_t lo = (std::min)(*selection_anchor_index_, display_index);
        const size_t hi = (std::max)(*selection_anchor_index_, display_index);
        for (size_t i = lo; i <= hi && i < snapshot_->GetVisibleCount(); ++i) {
            selected_id_hashes_.insert(snapshot_->GetSortedEntry(i).id_hash);
        }
        focused_display_index_ = display_index;
    } else {
        if (selected_id_hashes_.contains(entry.id_hash)) {
            selected_id_hashes_.erase(entry.id_hash);
            if (selection_summary_cache_valid_ && !entry.is_directory) {
                cached_selected_files_bytes_ = (cached_selected_files_bytes_ >= entry.file_size)
                    ? (cached_selected_files_bytes_ - entry.file_size)
                    : 0;
            }
        } else {
            selected_id_hashes_.insert(entry.id_hash);
            if (selection_summary_cache_valid_ && !entry.is_directory) {
                cached_selected_files_bytes_ += entry.file_size;
            }
        }
        focused_display_index_ = display_index;
        selection_anchor_index_ = display_index;
    }

    NotifySelectionChanged();
    const size_t new_sel_count = selected_id_hashes_.size();
    const bool sole_border_changed =
        IsEffectiveDetailsView() &&
        ((prev_sel_count == 1 && new_sel_count > 1) ||
         (prev_sel_count > 1 && new_sel_count == 1));
    if (is_shift_range || sole_border_changed) {
        Invalidate();
    } else {
        InvalidateViewportItemPair(prev_focused, display_index);
        InvalidateHeaderCheckboxIfStateChanged(
            prev_sel_count, new_sel_count, snapshot_->GetVisibleCount());
    }
}

void FileListViewport::ToggleSelectAllFromHeader() {
    if (!snapshot_ || snapshot_->GetVisibleCount() == 0) {
        return;
    }
    const size_t total_vis = snapshot_->GetVisibleCount();
    if (selected_id_hashes_.size() >= total_vis) {
        ClearSelection();
    } else {
        SelectAll();
    }
}

void FileListViewport::InvalidateDetailsHeaderRect() {
    const RectF local = GetLocalBounds();
    if (!local.IsEmpty()) {
        InvalidateLocalRect(
            RectF::FromXYWH(0.0f, 0.0f, local.Width(), kDetailsHeaderHeightDip).Inflate(2.0f, 2.0f));
    }
}

void FileListViewport::InvalidateViewportItemPair(
    std::optional<size_t> old_index,
    std::optional<size_t> new_index) {
    if (viewport_) {
        viewport_->InvalidateItemPair(old_index, new_index);
    } else {
        Invalidate();
    }
}

void FileListViewport::InvalidateHeaderCheckboxIfStateChanged(
    size_t prev_selected_count,
    size_t new_selected_count,
    size_t total_visible) {
    if (!IsEffectiveDetailsView() || !show_item_checkboxes_) {
        return;
    }
    const bool prev_empty = (prev_selected_count == 0);
    const bool new_empty = (new_selected_count == 0);
    const bool prev_all = (total_visible > 0 && prev_selected_count >= total_visible);
    const bool new_all = (total_visible > 0 && new_selected_count >= total_visible);
    if (prev_empty != new_empty || prev_all != new_all) {
        InvalidateLocalRect(GetHeaderSelectAllCheckboxRectDip().Inflate(2.0f, 2.0f));
    }
}

void FileListViewport::SetDropHighlightedIndex(std::optional<size_t> next_highlight) {
    if (drop_highlighted_index_ != next_highlight) {
        const auto prev = drop_highlighted_index_;
        drop_highlighted_index_ = next_highlight;
        InvalidateViewportItemPair(prev, drop_highlighted_index_);
    }
}

void FileListViewport::UpdateHoveredItemCheckbox(PointF viewport_local_pos_dip) {
    std::optional<size_t> next_cb;
    if (show_item_checkboxes_ && !IsPointInDetailsRightBlankZone(viewport_local_pos_dip)) {
        next_cb = HitTestItemCheckboxAtViewportPoint(viewport_local_pos_dip);
    }
    if (next_cb != hovered_checkbox_index_) {
        const auto prev_cb = hovered_checkbox_index_;
        hovered_checkbox_index_ = next_cb;
        InvalidateViewportItemPair(prev_cb, hovered_checkbox_index_);
    }
}

std::optional<size_t> FileListViewport::HitTestHeaderDividerIndex(
    PointF local_pos_dip) const noexcept {
    if (!IsEffectiveDetailsView() ||
        local_pos_dip.y < 0.0f ||
        local_pos_dip.y > kDetailsHeaderHeightDip) {
        return std::nullopt;
    }
    const auto widths = GetColumnWidthsArray();
    const size_t col_count = GetActiveColumnCount();
    float div_x = -horizontal_scroll_dip_;
    for (size_t i = 0; i < col_count; ++i) {
        div_x += widths[i];
        if (std::abs(local_pos_dip.x - div_x) <= kColumnDividerHitRadiusDip) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<size_t> FileListViewport::HitTestHeaderColumnIndex(
    PointF local_pos_dip) const noexcept {
    if (!IsEffectiveDetailsView() ||
        local_pos_dip.y < 0.0f ||
        local_pos_dip.y > kDetailsHeaderHeightDip) {
        return std::nullopt;
    }
    const auto widths = GetColumnWidthsArray();
    const size_t col_count = GetActiveColumnCount();
    float x = -horizontal_scroll_dip_;
    for (size_t i = 0; i < col_count; ++i) {
        if (local_pos_dip.x >= x && local_pos_dip.x < x + widths[i]) {
            return i;
        }
        x += widths[i];
    }
    return std::nullopt;
}

void FileListViewport::OnMouseMove(ui::MouseEvent& event) {
    const PointF pt = event.local_pos_dip;

    if (dragging_divider_col_.has_value()) {
        const float delta_x = pt.x - divider_drag_start_x_dip_;
        SetColumnWidthByIndex(*dragging_divider_col_, divider_drag_start_width_dip_ + delta_x);
        event.handled = true;
        return;
    }

    if (IsEffectiveDetailsView() && pt.y <= kDetailsHeaderHeightDip) {
        const auto div_idx = HitTestHeaderDividerIndex(pt);
        if (div_idx != hovered_divider_col_) {
            hovered_divider_col_ = div_idx;
            InvalidateDetailsHeaderRect();
        }
        if (div_idx.has_value()) {
            SetCursor(ui::CursorType::SizeWE);
            if (hovered_header_col_.has_value() || hovered_header_checkbox_) {
                hovered_header_col_.reset();
                hovered_header_checkbox_ = false;
                InvalidateDetailsHeaderRect();
            }
            event.handled = true;
            return;
        }

        SetCursor(ui::CursorType::Arrow);
        const bool on_hdr_cb = HitTestHeaderSelectAllCheckbox(pt);
        if (on_hdr_cb) {
            if (!hovered_header_checkbox_ || hovered_header_col_.has_value()) {
                hovered_header_checkbox_ = true;
                hovered_header_col_.reset();
                InvalidateDetailsHeaderRect();
            }
            event.handled = true;
            return;
        }
        const auto col_idx = HitTestHeaderColumnIndex(pt);
        if (col_idx != hovered_header_col_ || hovered_header_checkbox_) {
            hovered_header_checkbox_ = false;
            hovered_header_col_ = col_idx;
            InvalidateDetailsHeaderRect();
        }
        event.handled = true;
        return;
    }

    if (hovered_header_col_.has_value() || hovered_divider_col_.has_value() || hovered_header_checkbox_) {
        hovered_header_col_.reset();
        hovered_divider_col_.reset();
        hovered_header_checkbox_ = false;
        InvalidateDetailsHeaderRect();
    }
    SetCursor(ui::CursorType::Arrow);

    if (GetHost() == nullptr && viewport_ != nullptr && !event.handled) {
        ui::MouseEvent child_ev = event;
        child_ev.local_pos_dip = PointF{
            pt.x - viewport_->GetBounds().left,
            pt.y - viewport_->GetBounds().top};
        viewport_->OnMouseMove(child_ev);
        event.handled = child_ev.handled;
    }
}

void FileListViewport::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    const bool had_hdr_hover =
        hovered_header_col_.has_value() || hovered_divider_col_.has_value() || hovered_header_checkbox_;
    const auto prev_cb_idx = hovered_checkbox_index_;
    if (had_hdr_hover || prev_cb_idx.has_value()) {
        hovered_header_col_.reset();
        hovered_divider_col_.reset();
        hovered_header_checkbox_ = false;
        hovered_checkbox_index_.reset();
        if (had_hdr_hover) {
            InvalidateDetailsHeaderRect();
        }
        if (prev_cb_idx.has_value()) {
            InvalidateViewportItemPair(prev_cb_idx, std::nullopt);
        }
    }
    SetCursor(ui::CursorType::Arrow);
}

void FileListViewport::OnMouseDown(ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
    if (!rename_controller_.IsRenaming()) {
        RequestFocus();
    }

    const PointF pt = event.local_pos_dip;
    if (IsEffectiveDetailsView() &&
        pt.y <= kDetailsHeaderHeightDip &&
        event.button == ui::MouseButton::Left) {
        const auto div_idx = HitTestHeaderDividerIndex(pt);
        if (div_idx.has_value()) {
            dragging_divider_col_ = *div_idx;
            divider_drag_start_x_dip_ = pt.x;
            divider_drag_start_width_dip_ = GetColumnWidthsArray()[*div_idx];
            CaptureMouse();
            event.handled = true;
            return;
        }

        if (HitTestHeaderSelectAllCheckbox(pt)) {
            ToggleSelectAllFromHeader();
            event.handled = true;
            return;
        }

        const auto col_idx = HitTestHeaderColumnIndex(pt);
        if (col_idx.has_value() && on_sort_changed_) {
            const bool use_date_added = ShouldUseDateAddedColumn(snapshot_.get());
            const FileListDetailsColumnKind col_kind = GetActiveColumns()[*col_idx];
            const shell_view::ShellSortField target_field =
                ColumnKindToSortField(col_kind, use_date_added);
            const bool is_relevance_order =
                snapshot_ != nullptr && snapshot_->is_search_result && snapshot_->search_using_relevance_order;
            const shell_view::ShellSortField cur_field =
                snapshot_ ? snapshot_->sort_field : shell_view::ShellSortField::Name;
            const bool cur_asc = snapshot_ ? snapshot_->sort_ascending : true;
            const bool next_asc = (!is_relevance_order && target_field == cur_field)
                ? !cur_asc
                : shell_view::DefaultSortAscendingForField(target_field);
            on_sort_changed_(target_field, next_asc);
            event.handled = true;
            return;
        }
    }

    if (GetHost() == nullptr && viewport_ != nullptr && !event.handled) {
        ui::MouseEvent child_ev = event;
        child_ev.local_pos_dip = PointF{
            pt.x - viewport_->GetBounds().left,
            pt.y - viewport_->GetBounds().top};
        viewport_->OnMouseDown(child_ev);
        event.handled = child_ev.handled;
    }
}

void FileListViewport::OnMouseUp(ui::MouseEvent& event) {
    if (dragging_divider_col_.has_value() && event.button == ui::MouseButton::Left) {
        dragging_divider_col_.reset();
        ReleaseMouseCapture();
        event.handled = true;
        return;
    }
    marquee_base_captured_ = false;
    marquee_base_selected_hashes_.clear();

    if (GetHost() == nullptr && viewport_ != nullptr && !event.handled) {
        ui::MouseEvent child_ev = event;
        child_ev.local_pos_dip = PointF{
            event.local_pos_dip.x - viewport_->GetBounds().left,
            event.local_pos_dip.y - viewport_->GetBounds().top};
        viewport_->OnMouseUp(child_ev);
        event.handled = child_ev.handled;
    }
}

void FileListViewport::OnMouseDoubleClick(ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    const PointF pt = event.local_pos_dip;
    if (IsEffectiveDetailsView() &&
        pt.y <= kDetailsHeaderHeightDip &&
        event.button == ui::MouseButton::Left) {
        const auto div_idx = HitTestHeaderDividerIndex(pt);
        if (div_idx.has_value()) {
            // Double-clicking column divider runs Sampled Top-32 Auto-Fit!
            AutoFitColumnWidthSampled(*div_idx);
            event.handled = true;
            return;
        }
        if (HitTestHeaderSelectAllCheckbox(pt)) {
            ToggleSelectAllFromHeader();
            event.handled = true;
            return;
        }
    }

    if (GetHost() == nullptr && viewport_ != nullptr && !event.handled) {
        ui::MouseEvent child_ev = event;
        child_ev.local_pos_dip = PointF{
            pt.x - viewport_->GetBounds().left,
            pt.y - viewport_->GetBounds().top};
        viewport_->OnMouseDoubleClick(child_ev);
        event.handled = child_ev.handled;
    }
}

void FileListViewport::OnMouseWheel(ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    // Ctrl+MouseWheel smoothly steps view modes:
    // Details <-> SmallIcons <-> MediumIcons <-> LargeIcons <-> ExtraLargeIcons!
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl)) {
        if (IsStorageTilesView()) {
            ctrl_wheel_accum_ = 0.0f;
            event.handled = true;
            return;
        }
        ctrl_wheel_accum_ += event.wheel_delta;
        int steps = 0;
        if (ctrl_wheel_accum_ >= 1.0f) {
            steps = static_cast<int>(std::floor(ctrl_wheel_accum_));
            ctrl_wheel_accum_ -= static_cast<float>(steps);
        } else if (ctrl_wheel_accum_ <= -1.0f) {
            steps = static_cast<int>(std::ceil(ctrl_wheel_accum_));
            ctrl_wheel_accum_ -= static_cast<float>(steps);
        }
        if (steps != 0) {
            const int cur = static_cast<int>(view_mode_);
            const int next = std::clamp(cur + (steps > 0 ? 1 : -1), 0, 4);
            SetViewMode(static_cast<FileExplorerViewMode>(next), true);
        }
        event.handled = true;
        return;
    }
    ctrl_wheel_accum_ = 0.0f;

    // Shift + MouseWheel scrolls horizontally when columns overflow
    if ((ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) || event.is_horizontal_wheel) &&
        h_scrollbar_ && h_scrollbar_->IsVisible()) {
        const float max_x = h_scrollbar_->GetMaxScrollOffset();
        if (max_x > 0.5f) {
            if (IsInlineRenaming()) {
                CommitInlineRenameIfActive();
                if (IsInlineRenaming()) {
                    event.handled = true;
                    return;
                }
            }
            h_smooth_scroll_.HandleWheel(
                this,
                horizontal_scroll_dip_,
                max_x,
                event.wheel_delta,
                64.0f,
                [this](float new_x) {
                    if (std::abs(new_x - horizontal_scroll_dip_) > 0.05f) {
                        horizontal_scroll_dip_ = new_x;
                        if (h_scrollbar_) {
                            h_scrollbar_->SetScrollOffset(horizontal_scroll_dip_);
                        }
                        Invalidate();
                    }
                },
                event.raw_wheel_delta);
        }
        event.handled = true;
    }
}

// ============================================================================
// Item Click, Double-Click, Marquee Selection & Keyboard Shortcuts
// ============================================================================

void FileListViewport::HandleItemClick(size_t display_index, const ui::MouseEvent& event) {
    const uint64_t pending_rename_candidate = pending_slow_rename_hash_;
    const uint64_t pending_down_tick = pending_slow_rename_down_tick_ms_;
    pending_slow_rename_hash_ = 0;
    pending_slow_rename_down_tick_ms_ = 0;

    if (!snapshot_ || display_index >= snapshot_->GetVisibleCount()) {
        return;
    }
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
    if (!rename_controller_.IsRenaming()) {
        RequestFocus();
    }
    marquee_base_captured_ = false;

    const DirectoryEntry& entry = snapshot_->GetSortedEntry(display_index);

    // Middle-click on a folder opens it directly in a new background tab!
    if (event.button == ui::MouseButton::Middle) {
        if (entry.is_directory) {
            ActivateEntryAtIndex(display_index, SidebarOpenDisposition::NewBackgroundTab);
        }
        return;
    }

    if (event.button != ui::MouseButton::Left) {
        return;
    }

    const bool has_ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool has_shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool has_alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);

    const auto prev_focused = focused_display_index_;
    const size_t prev_sel_count = selected_id_hashes_.size();
    const size_t total_vis = snapshot_->GetVisibleCount();
    const bool prev_sole_was_focused =
        (prev_sel_count == 1 && prev_focused.has_value() && *prev_focused < total_vis &&
         selected_id_hashes_.contains(snapshot_->GetSortedEntry(*prev_focused).id_hash));
    bool can_narrow_invalidate = false;

    shift_range_active_ = false;
    if (has_shift && selection_anchor_index_.has_value()) {
        InvalidateSelectionSummaryCache();
        if (!has_ctrl) {
            selected_id_hashes_.clear();
        }
        const size_t lo = (std::min)(*selection_anchor_index_, display_index);
        const size_t hi = (std::max)(*selection_anchor_index_, display_index);
        for (size_t i = lo; i <= hi && i < snapshot_->GetVisibleCount(); ++i) {
            selected_id_hashes_.insert(snapshot_->GetSortedEntry(i).id_hash);
        }
        focused_display_index_ = display_index;
    } else if (has_ctrl) {
        if (selected_id_hashes_.contains(entry.id_hash)) {
            selected_id_hashes_.erase(entry.id_hash);
            if (selection_summary_cache_valid_ && !entry.is_directory) {
                cached_selected_files_bytes_ = (cached_selected_files_bytes_ >= entry.file_size)
                    ? (cached_selected_files_bytes_ - entry.file_size)
                    : 0;
            }
        } else {
            selected_id_hashes_.insert(entry.id_hash);
            if (selection_summary_cache_valid_ && !entry.is_directory) {
                cached_selected_files_bytes_ += entry.file_size;
            }
        }
        focused_display_index_ = display_index;
        selection_anchor_index_ = display_index;
        can_narrow_invalidate = true;
    } else {
        const bool was_sole_selected =
            (selected_id_hashes_.size() == 1 && selected_id_hashes_.contains(entry.id_hash));
        can_narrow_invalidate = (prev_sel_count == 0) || prev_sole_was_focused || was_sole_selected;
        selected_id_hashes_.clear();
        selected_id_hashes_.insert(entry.id_hash);
        cached_selected_files_bytes_ = entry.is_directory ? 0ULL : entry.file_size;
        selection_summary_cache_valid_ = true;
        focused_display_index_ = display_index;
        selection_anchor_index_ = display_index;

        if (!was_sole_selected) {
            last_selected_click_hash_ = entry.id_hash;
            last_selected_click_down_tick_ms_ =
                (last_mouse_down_tick_ms_ != 0) ? last_mouse_down_tick_ms_ : ::GetTickCount64();
        } else if (!has_alt &&
                   pending_rename_candidate != 0 &&
                   pending_rename_candidate == entry.id_hash &&
                   !IsNonRenamableEntry(entry) &&
                   !rename_controller_.IsRenaming()) {
            HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
            if (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) {
                const uint64_t now_tick = ::GetTickCount64();
                const uint64_t dbl_ms =
                    static_cast<uint64_t>(std::clamp(::GetDoubleClickTime(), 100u, 5000u));
                const uint64_t held_ms = (pending_down_tick != 0 && now_tick >= pending_down_tick)
                    ? (now_tick - pending_down_tick)
                    : 0;

                armed_slow_rename_hash_ = entry.id_hash;
                armed_slow_rename_scroll_y_dip_ = viewport_ ? viewport_->GetScrollOffsetY() : 0.0f;
                armed_slow_rename_scroll_x_dip_ = horizontal_scroll_dip_;

                if (held_ms >= dbl_ms) {
                    NotifySelectionChanged();
                    InvalidateViewportItemPair(prev_focused, display_index);
                    InvalidateHeaderCheckboxIfStateChanged(
                        prev_sel_count, selected_id_hashes_.size(), total_vis);
                    HandleSlowRenameTimer();
                    return;
                }

                const UINT remaining_ms =
                    static_cast<UINT>((std::max)(uint64_t{10}, dbl_ms - held_ms));
                if (::SetTimer(hwnd, kSlowRenameTimerId, remaining_ms, nullptr) != 0) {
                    slow_rename_timer_running_ = true;
                } else {
                    armed_slow_rename_hash_ = 0;
                }
            }
        }
    }

    NotifySelectionChanged();
    const size_t new_sel_count = selected_id_hashes_.size();
    const bool sole_border_changed =
        IsEffectiveDetailsView() &&
        ((prev_sel_count == 1 && new_sel_count > 1) ||
         (prev_sel_count > 1 && new_sel_count == 1));
    if (can_narrow_invalidate && !sole_border_changed) {
        InvalidateViewportItemPair(prev_focused, display_index);
        InvalidateHeaderCheckboxIfStateChanged(
            prev_sel_count, new_sel_count, total_vis);
    } else {
        Invalidate();
    }
}

void FileListViewport::HandleItemDoubleClick(size_t display_index, const ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    last_selected_click_hash_ = 0;
    last_selected_click_down_tick_ms_ = 0;
    if (event.button != ui::MouseButton::Left || !snapshot_ ||
        display_index >= snapshot_->GetVisibleCount()) {
        return;
    }

    const DirectoryEntry& entry = snapshot_->GetSortedEntry(display_index);
    if (!selected_id_hashes_.contains(entry.id_hash)) {
        selected_id_hashes_.clear();
        selected_id_hashes_.insert(entry.id_hash);
        focused_display_index_ = display_index;
        selection_anchor_index_ = display_index;
        NotifySelectionChanged();
        Invalidate();
    }

    // Alt + DoubleClick opens native Properties dialog
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        ShowPropertiesForSelectedOrFolder();
        return;
    }

    SidebarOpenDisposition disp = SidebarOpenDisposition::CurrentTab;
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift)) {
        disp = SidebarOpenDisposition::NewWindow; // Shift+DoubleClick -> New Window
    } else if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl)) {
        disp = SidebarOpenDisposition::NewBackgroundTab; // Ctrl+DoubleClick -> New Tab
    }

    ActivateEntryAtIndex(display_index, disp);
}

void FileListViewport::ActivateEntryAtIndex(
    size_t display_index,
    SidebarOpenDisposition disposition) {
    if (!snapshot_ || display_index >= snapshot_->GetVisibleCount()) {
        return;
    }
    const DirectoryEntry& entry = snapshot_->GetSortedEntry(display_index);

    if (entry.is_directory) {
        if (entry.kind == shell_view::ShellItemKind::VirtualNetwork && desktop_model_ != nullptr) {
            (void)desktop_model_->OpenPathOrVirtualNode(
                entry.full_path,
                disposition == SidebarOpenDisposition::NewWindow);
            return;
        }
        if (on_navigate_folder_) {
            on_navigate_folder_(std::wstring(entry.full_path), disposition);
        }
        return;
    }

    if (snapshot_->is_portable_device_view) {
        const auto sort_field = ToLauncherSortField(snapshot_->sort_field);
        const bool sort_asc = snapshot_->sort_ascending;
        std::wstring wpd_path(entry.full_path);
        auto open_task = [wpd_path = std::move(wpd_path), sort_field, sort_asc]() {
            const std::wstring extracted =
                shell_view::PortableDeviceManager::ExtractVirtualFileToTemp(wpd_path);
            if (!extracted.empty()) {
                os::LaunchRequest req{};
                req.target = extracted;
                req.working_dir = std::filesystem::path(extracted).parent_path().wstring();
                req.kind = os::LaunchTargetKind::Win32App;
                req.folder_sort_field = sort_field;
                req.folder_sort_ascending = sort_asc;
                os::ProcessLauncher::LaunchAsync(std::move(req));
            }
        };
        if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
            thread_pool_->SubmitMta(std::move(open_task));
        } else {
            std::thread(std::move(open_task)).detach();
        }
        return;
    }

    if (snapshot_->is_zip_archive_view) {
        const auto split = ZipArchiveReader::SplitZipVirtualPath(entry.full_path);
        if (split && !split->inner_path.empty()) {
            const auto sort_field = ToLauncherSortField(snapshot_->sort_field);
            const bool sort_asc = snapshot_->sort_ascending;
            std::thread([archive = split->archive_path, inner = split->inner_path, sort_field, sort_asc]() {
                const std::wstring extracted = ZipArchiveReader::ExtractVirtualFileToTemp(archive, inner);
                if (!extracted.empty()) {
                    os::LaunchRequest req{};
                    req.target = extracted;
                    req.working_dir = std::filesystem::path(extracted).parent_path().wstring();
                    req.kind = os::LaunchTargetKind::Win32App;
                    req.folder_sort_field = sort_field;
                    req.folder_sort_ascending = sort_asc;
                    os::ProcessLauncher::LaunchAsync(std::move(req));
                }
            }).detach();
        }
        return;
    }

    if (entry.extension == L".zip" && ZipArchiveReader::ShouldBrowseZipInLiteShell()) {
        if (on_navigate_folder_) {
            on_navigate_folder_(std::wstring(entry.full_path), disposition);
        }
        return;
    }

    if (on_mount_disk_image_ &&
        os::DriveStorageUtils::IsDiskImageExtension(entry.extension) &&
        os::ProcessLauncher::ShouldMountDiskImageOnOpen(entry.extension)) {
        on_mount_disk_image_(std::wstring(entry.full_path), disposition);
        return;
    }

    if (desktop_model_ != nullptr && entry.is_shortcut) {
        (void)desktop_model_->OpenPathOrVirtualNode(
            entry.full_path,
            disposition == SidebarOpenDisposition::NewWindow);
        return;
    }

    os::LaunchRequest req{};
    req.target = std::wstring(entry.full_path);
    req.working_dir = snapshot_->folder_path;
    req.kind = os::LaunchTargetKind::Win32App;
    req.folder_sort_field = ToLauncherSortField(snapshot_->sort_field);
    req.folder_sort_ascending = snapshot_->sort_ascending;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

void FileListViewport::HandleMarqueeSelection(
    const RectF& document_rect_dip,
    ui::MarqueeCombineMode mode) {
    CancelSlowRenameTimer();
    if (!snapshot_ || !viewport_) {
        return;
    }
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
    if (!rename_controller_.IsRenaming()) {
        RequestFocus();
    }

    const PointF cur_anchor = viewport_->GetMarqueeBox().GetAnchorDocumentPoint();
    PointF last_anchor{-1e9f, -1e9f};
    {
        std::lock_guard<std::mutex> lock(g_viewport_aux_mutex);
        last_anchor = g_viewport_aux_map[this].last_marquee_anchor_doc_dip;
    }
    const bool new_marquee_session =
        !marquee_base_captured_ ||
        std::abs(cur_anchor.x - last_anchor.x) > 1e-4f ||
        std::abs(cur_anchor.y - last_anchor.y) > 1e-4f;
    if (new_marquee_session) {
        if (mode == ui::MarqueeCombineMode::Replace) {
            marquee_base_selected_hashes_.clear();
            selected_id_hashes_.clear();
            cached_selected_files_bytes_ = 0;
            selection_summary_cache_valid_ = true;
        } else {
            marquee_base_selected_hashes_ = selected_id_hashes_;
            if (!selection_summary_cache_valid_) {
                (void)ComputeSelectionSummary();
            }
        }
        last_marquee_hit_indices_.clear();
        shift_range_active_ = false;
        marquee_base_captured_ = true;
        std::lock_guard<std::mutex> lock(g_viewport_aux_mutex);
        g_viewport_aux_map[this].last_marquee_anchor_doc_dip = cur_anchor;
    }

    std::vector<size_t> hit_indices;
    if (IsEffectiveDetailsView() && !document_rect_dip.IsEmpty()) {
        const float max_item_doc_x = GetDetailsContentRightEdgeDip();
        if (document_rect_dip.left < max_item_doc_x && document_rect_dip.right > 0.0f) {
            RectF clamped_doc_rect = document_rect_dip;
            clamped_doc_rect.right = (std::min)(clamped_doc_rect.right, max_item_doc_x);
            viewport_->QueryItemsIntersectingDocumentRect(clamped_doc_rect, hit_indices);
        }
    } else {
        viewport_->QueryItemsIntersectingDocumentRect(document_rect_dip, hit_indices);
    }

    // Incremental O(Delta) diff against last_marquee_hit_indices_ (both sorted ascending)
    // eliminates O(N) hash-set copies and O(N) ComputeSelectionSummary scans on every mouse move!
    const size_t vis_count = snapshot_->GetVisibleCount();
    auto apply_index_state = [&](size_t idx, bool in_box) {
        if (idx >= vis_count) {
            return;
        }
        const DirectoryEntry& e = snapshot_->GetSortedEntry(idx);
        const uint64_t h = e.id_hash;
        bool desired = in_box;
        if (mode == ui::MarqueeCombineMode::Append) {
            desired = in_box || marquee_base_selected_hashes_.contains(h);
        } else if (mode == ui::MarqueeCombineMode::Invert) {
            const bool base_sel = marquee_base_selected_hashes_.contains(h);
            desired = in_box ? !base_sel : base_sel;
        }
        if (desired) {
            if (selected_id_hashes_.insert(h).second && selection_summary_cache_valid_ && !e.is_directory) {
                cached_selected_files_bytes_ += e.file_size;
            }
        } else {
            if (selected_id_hashes_.erase(h) > 0 && selection_summary_cache_valid_ && !e.is_directory) {
                cached_selected_files_bytes_ = (cached_selected_files_bytes_ >= e.file_size)
                    ? (cached_selected_files_bytes_ - e.file_size)
                    : 0;
            }
        }
    };

    size_t oi = 0;
    size_t ni = 0;
    bool any_changed = new_marquee_session;
    while (oi < last_marquee_hit_indices_.size() || ni < hit_indices.size()) {
        if (oi < last_marquee_hit_indices_.size() &&
            (ni >= hit_indices.size() || last_marquee_hit_indices_[oi] < hit_indices[ni])) {
            apply_index_state(last_marquee_hit_indices_[oi++], false);
            any_changed = true;
        } else if (ni < hit_indices.size() &&
                   (oi >= last_marquee_hit_indices_.size() || hit_indices[ni] < last_marquee_hit_indices_[oi])) {
            apply_index_state(hit_indices[ni++], true);
            any_changed = true;
        } else {
            ++oi;
            ++ni;
        }
    }
    last_marquee_hit_indices_ = std::move(hit_indices);

    if (!last_marquee_hit_indices_.empty()) {
        focused_display_index_ = last_marquee_hit_indices_.back();
    }
    if (any_changed) {
        NotifySelectionChanged();
    }
    Invalidate();
}

void FileListViewport::StartOutboundOleDrag(size_t anchor_display_index) {
    CancelSlowRenameTimer();
    if (!snapshot_ || anchor_display_index >= snapshot_->GetVisibleCount()) {
        return;
    }
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
    if (!rename_controller_.IsRenaming()) {
        RequestFocus();
    }
    marquee_base_captured_ = false;
    marquee_base_selected_hashes_.clear();

    const DirectoryEntry& anchor_entry = snapshot_->GetSortedEntry(anchor_display_index);
    if (!selected_id_hashes_.contains(anchor_entry.id_hash)) {
        selected_id_hashes_.clear();
        selected_id_hashes_.insert(anchor_entry.id_hash);
        focused_display_index_ = anchor_display_index;
        selection_anchor_index_ = anchor_display_index;
        NotifySelectionChanged();
        Invalidate();
    } else if (focused_display_index_ != anchor_display_index) {
        focused_display_index_ = anchor_display_index;
        Invalidate();
    }

    // Place grabbed anchor entry first so the drag thumbnail matches the grabbed item
    std::vector<std::wstring> drag_paths;
    drag_paths.reserve(selected_id_hashes_.size());
    bool any_virtual = anchor_entry.is_virtual_node ||
                       anchor_entry.full_path.starts_with(L"shell:") ||
                       anchor_entry.full_path.starts_with(L"::{") ||
                       shell_view::IsLinuxWslRootPath(anchor_entry.full_path) ||
                       shell_view::IsLinuxWslDistroRootPath(anchor_entry.full_path) ||
                       shell_view::IsUncHostRootPath(anchor_entry.full_path) ||
                       shell_view::IsUncShareRootPath(anchor_entry.full_path);
    drag_paths.emplace_back(anchor_entry.full_path);
    for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
        if (i == anchor_display_index) {
            continue;
        }
        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
        if (selected_id_hashes_.contains(e.id_hash)) {
            if (e.is_virtual_node || e.full_path.starts_with(L"shell:") || e.full_path.starts_with(L"::{") ||
                shell_view::IsLinuxWslRootPath(e.full_path) ||
                shell_view::IsLinuxWslDistroRootPath(e.full_path) ||
                shell_view::IsUncHostRootPath(e.full_path) ||
                shell_view::IsUncShareRootPath(e.full_path)) {
                any_virtual = true;
            }
            drag_paths.emplace_back(e.full_path);
        }
    }

    if (!drag_paths.empty()) {
        CustomOleDragHandler custom_cb;
        {
            std::lock_guard<std::mutex> lock(g_viewport_aux_mutex);
            if (auto it = g_viewport_aux_map.find(this); it != g_viewport_aux_map.end()) {
                custom_cb = it->second.custom_ole_drag_cb;
            }
        }
        if (custom_cb) {
            custom_cb(drag_paths);
        } else if (snapshot_ && snapshot_->is_portable_device_view) {
            // Do not perform synchronous WPD USB extraction on the UI STA thread (would stall the
            // entire shell/taskbar for large files/folders). Use async Ctrl+C / Ctrl+V for WPD copy.
            return;
        } else if (snapshot_ && snapshot_->is_zip_archive_view) {
            const std::vector<std::wstring> staged =
                ZipArchiveReader::ExtractVirtualPathsToTempStage(drag_paths);
            if (!staged.empty()) {
                (void)shell_view::OleDragDropEngine::PerformFileDragDrop(staged, DROPEFFECT_COPY);
            }
        } else {
            const auto alive = alive_token_;
            const DWORD allowed_effects = any_virtual
                ? DROPEFFECT_LINK
                : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
            const DWORD performed =
                shell_view::OleDragDropEngine::PerformFileDragDrop(drag_paths, allowed_effects);
            if (performed != DROPEFFECT_NONE &&
                alive && alive->load(std::memory_order_acquire) &&
                on_outbound_drag_completed_) {
                on_outbound_drag_completed_(performed);
            }
        }
    }
}

shell_view::ContextMenuCallbacks FileListViewport::BuildViewportContextMenuCallbacks() {
    shell_view::ContextMenuCallbacks cbs{};
    cbs.is_in_file_manager = true;
    cbs.is_in_search_results = (snapshot_ != nullptr && snapshot_->is_search_result);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    cbs.on_open_folder_in_host = [weak_self](const std::wstring& folder_path, int disposition) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            if (self->on_navigate_folder_) {
                SidebarOpenDisposition disp = SidebarOpenDisposition::CurrentTab;
                if (disposition == 1) {
                    disp = SidebarOpenDisposition::NewForegroundTab;
                } else if (disposition == 2) {
                    disp = SidebarOpenDisposition::NewWindow;
                }
                self->on_navigate_folder_(folder_path, disp);
            }
        }
    };
    cbs.on_before_file_mutation = [weak_self](std::span<const std::wstring> paths) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            if (self->on_before_file_mutation_) {
                self->on_before_file_mutation_(paths);
            }
        }
    };
    cbs.on_request_inline_rename = [weak_self](const std::wstring&) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            (void)self->BeginInlineRenameFocusedItem();
        }
    };
    cbs.on_select_details_view = [weak_self]() {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            self->SetViewMode(FileExplorerViewMode::Details, true);
        }
    };
    cbs.on_change_icon_size_tier = [weak_self](shell_view::IconSizeTier new_tier) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            switch (new_tier) {
                case shell_view::IconSizeTier::Small:
                    self->SetViewMode(FileExplorerViewMode::SmallIcons, true);
                    break;
                case shell_view::IconSizeTier::Medium:
                    self->SetViewMode(FileExplorerViewMode::MediumIcons, true);
                    break;
                case shell_view::IconSizeTier::Large:
                    self->SetViewMode(FileExplorerViewMode::LargeIcons, true);
                    break;
                case shell_view::IconSizeTier::ExtraLarge:
                    self->SetViewMode(FileExplorerViewMode::ExtraLargeIcons, true);
                    break;
            }
        }
    };
    cbs.on_change_sort = [weak_self](shell_view::ShellSortField field, bool asc) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            if (self->on_sort_changed_) {
                self->on_sort_changed_(field, asc);
            }
        }
    };
    cbs.on_refresh = [weak_self]() {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            if (self->on_refresh_requested_) {
                self->on_refresh_requested_();
            }
        }
    };
    cbs.on_new_item_created = [weak_self](const std::wstring& created_path) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            self->pending_auto_rename_created_path_ = created_path;
            if (self->on_refresh_requested_) {
                self->on_refresh_requested_();
            }
        }
    };
    if (on_toggle_command_bar_) {
        cbs.on_toggle_command_bar = [weak_self](bool show) {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<FileListViewport*>(locked.get());
                if (self->on_toggle_command_bar_) {
                    self->on_toggle_command_bar_(show);
                }
            }
        };
    }
    if (on_toggle_nav_pane_) {
        cbs.on_toggle_nav_pane = [weak_self](bool show) {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<FileListViewport*>(locked.get());
                if (self->on_toggle_nav_pane_) {
                    self->on_toggle_nav_pane_(show);
                }
            }
        };
    }
    return cbs;
}

void FileListViewport::HandleItemContextMenu(
    std::optional<size_t> display_index,
    const ui::MouseEvent& event,
    const ui::PopupMenuPlacement* custom_placement) {
    CancelSlowRenameTimer();
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr || !snapshot_) {
        return;
    }
    if (custom_placement == nullptr && !rename_controller_.IsRenaming()) {
        RequestFocus();
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    HWND hwnd = GetHost()->GetHwnd();
    PointI screen_pt{};
    if (custom_placement != nullptr) {
        screen_pt = custom_placement->anchor_pt;
    } else {
        POINT pt{
            DipToPhysical(event.window_pos_dip.x, GetHost()->GetDpi()),
            DipToPhysical(event.window_pos_dip.y, GetHost()->GetDpi())};
        ::ClientToScreen(hwnd, &pt);
        screen_pt = PointI{pt.x, pt.y};
    }

    shell_view::ContextMenuCallbacks cbs = BuildViewportContextMenuCallbacks();

    if (snapshot_->is_portable_device_view) {
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        const bool is_writable = !snapshot_->is_read_only_volume && !snapshot_->is_portable_device_root;
        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        std::vector<ui::PopupMenuItem> items;

        if (display_index.has_value() && *display_index < snapshot_->GetVisibleCount()) {
            const DirectoryEntry& clicked = snapshot_->GetSortedEntry(*display_index);
            if (!selected_id_hashes_.contains(clicked.id_hash)) {
                selected_id_hashes_.clear();
                selected_id_hashes_.insert(clicked.id_hash);
                focused_display_index_ = *display_index;
                selection_anchor_index_ = *display_index;
                NotifySelectionChanged();
                Invalidate();
            }
            const size_t target_idx = *display_index;
            const bool clicked_is_dir = clicked.is_directory;

            ui::PopupMenuItem open_it{};
            open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
            open_it.is_default = true;
            open_it.icon = clicked_is_dir ? core::FluentIconGlyph::Folder : core::FluentIconGlyph::OpenInNewWindow;
            open_it.on_invoke = [weak_self, target_idx]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<FileListViewport*>(locked.get())->ActivateEntryAtIndex(
                        target_idx, SidebarOpenDisposition::CurrentTab);
                }
            };
            items.push_back(std::move(open_it));

            if (clicked_is_dir) {
                ui::PopupMenuItem open_tab{};
                open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
                open_tab.icon = core::FluentIconGlyph::Add;
                open_tab.on_invoke = [weak_self, target_idx]() {
                    if (auto locked = weak_self.lock()) {
                        static_cast<FileListViewport*>(locked.get())->ActivateEntryAtIndex(
                            target_idx, SidebarOpenDisposition::NewForegroundTab);
                    }
                };
                items.push_back(std::move(open_tab));

                ui::PopupMenuItem open_win{};
                open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
                open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
                open_win.on_invoke = [weak_self, target_idx]() {
                    if (auto locked = weak_self.lock()) {
                        static_cast<FileListViewport*>(locked.get())->ActivateEntryAtIndex(
                            target_idx, SidebarOpenDisposition::NewWindow);
                    }
                };
                items.push_back(std::move(open_win));
            }

            if (!snapshot_->is_portable_device_root) {
                items.push_back(ui::PopupMenuItem::Separator());

                ui::PopupMenuItem copy_it{};
                copy_it.label = is_en ? L"Copy" : ZhUiC(L"复制");
                copy_it.shortcut_hint = L"Ctrl+C";
                copy_it.icon = core::FluentIconGlyph::Copy;
                copy_it.on_invoke = [weak_self]() {
                    if (auto locked = weak_self.lock()) {
                        static_cast<FileListViewport*>(locked.get())->CopySelectedToClipboard(false);
                    }
                };
                items.push_back(std::move(copy_it));

                if (is_writable) {
                    if (selected_id_hashes_.size() == 1) {
                        ui::PopupMenuItem ren_it{};
                        ren_it.label = is_en ? L"Rename" : ZhUiC(L"重命名");
                        ren_it.shortcut_hint = L"F2";
                        ren_it.icon = core::FluentIconGlyph::Rename;
                        ren_it.on_invoke = [weak_self]() {
                            if (auto locked = weak_self.lock()) {
                                (void)static_cast<FileListViewport*>(locked.get())->BeginInlineRenameFocusedItem();
                            }
                        };
                        items.push_back(std::move(ren_it));
                    }
                    ui::PopupMenuItem del_it{};
                    del_it.label = is_en ? L"Delete" : ZhUiC(L"删除");
                    del_it.shortcut_hint = L"Del";
                    del_it.icon = core::FluentIconGlyph::Delete;
                    del_it.on_invoke = [weak_self]() {
                        if (auto locked = weak_self.lock()) {
                            static_cast<FileListViewport*>(locked.get())->DeleteSelectedItems(true);
                        }
                    };
                    items.push_back(std::move(del_it));
                }
            }
        } else {
            if (custom_placement == nullptr) {
                ClearSelection();
            }
            if (is_writable) {
                if (shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
                    ui::PopupMenuItem paste_it{};
                    paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
                    paste_it.shortcut_hint = L"Ctrl+V";
                    paste_it.icon = core::FluentIconGlyph::Paste;
                    paste_it.on_invoke = [weak_self]() {
                        if (auto locked = weak_self.lock()) {
                            static_cast<FileListViewport*>(locked.get())->PasteFromClipboardIntoCurrentDirectory();
                        }
                    };
                    items.push_back(std::move(paste_it));
                }
                ui::PopupMenuItem new_dir_it{};
                new_dir_it.label = is_en ? L"New folder" : ZhUiC(L"新建文件夹");
                new_dir_it.shortcut_hint = L"Ctrl+Shift+N";
                new_dir_it.icon = core::FluentIconGlyph::Folder;
                new_dir_it.on_invoke = [weak_self]() {
                    if (auto locked = weak_self.lock()) {
                        static_cast<FileListViewport*>(locked.get())->CreateNewFolderInCurrentDirectory();
                    }
                };
                items.push_back(std::move(new_dir_it));
                items.push_back(ui::PopupMenuItem::Separator());
            }
            ui::PopupMenuItem ref_it{};
            ref_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
            ref_it.icon = core::FluentIconGlyph::Refresh;
            ref_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<FileListViewport*>(locked.get());
                    if (self->on_refresh_requested_) {
                        self->on_refresh_requested_();
                    }
                }
            };
            items.push_back(std::move(ref_it));
        }

        auto& wpd_popup = ui::PopupMenuWindow::Shared();
        wpd_popup.BindServicesFromHostIfUnset(GetHost());
        if (custom_placement != nullptr) {
            ui::PopupMenuPlacement place = *custom_placement;
            place.min_width_dip = (std::max)(place.min_width_dip, 220.0f);
            (void)wpd_popup.ShowWithPlacement(hwnd, place, std::move(items));
        } else {
            (void)wpd_popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
        }
        return;
    }

    if (snapshot_->is_zip_archive_view) {
        const auto zip_split = ZipArchiveReader::SplitZipVirtualPath(snapshot_->folder_path);
        const std::wstring archive_path = zip_split ? zip_split->archive_path : std::wstring{};
        const std::filesystem::path archive_fs(archive_path);
        const std::wstring parent_dir = archive_fs.parent_path().wstring();
        const std::wstring extract_named_dir =
            (archive_fs.parent_path() / archive_fs.stem()).wstring();
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);

        std::vector<ui::PopupMenuItem> items;
        if (display_index.has_value() && *display_index < snapshot_->GetVisibleCount()) {
            const DirectoryEntry& clicked = snapshot_->GetSortedEntry(*display_index);
            if (!selected_id_hashes_.contains(clicked.id_hash)) {
                selected_id_hashes_.clear();
                selected_id_hashes_.insert(clicked.id_hash);
                focused_display_index_ = *display_index;
                selection_anchor_index_ = *display_index;
                NotifySelectionChanged();
                Invalidate();
            }
            const size_t target_idx = *display_index;
            const std::vector<std::wstring> selected_paths = GetSelectedPaths();
            std::weak_ptr<ui::Widget> weak_self = weak_from_this();

            ui::PopupMenuItem open_item{};
            open_item.label = is_en ? L"Open" : ZhUiC(L"打开");
            open_item.is_default = true;
            open_item.on_invoke = [weak_self, target_idx]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<FileListViewport*>(locked.get())->ActivateEntryAtIndex(
                        target_idx, SidebarOpenDisposition::CurrentTab);
                }
            };
            items.push_back(std::move(open_item));

            ui::PopupMenuItem copy_item{};
            copy_item.label = is_en ? L"Copy" : ZhUiC(L"复制");
            copy_item.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<FileListViewport*>(locked.get())->CopySelectedToClipboard(false);
                }
            };
            items.push_back(std::move(copy_item));

            if (!parent_dir.empty() && !selected_paths.empty()) {
                items.push_back(ui::PopupMenuItem::Separator());
                ui::PopupMenuItem extract_sel{};
                extract_sel.label = is_en ? L"Extract selected here" : ZhUiC(L"解压选中项到此处");
                extract_sel.on_invoke = [selected_paths, parent_dir]() {
                    std::thread([selected_paths, parent_dir]() {
                        for (const auto& vp : selected_paths) {
                            if (const auto sp = ZipArchiveReader::SplitZipVirtualPath(vp);
                                sp && !sp->inner_path.empty()) {
                                (void)ZipArchiveReader::ExtractToDirectory(
                                    sp->archive_path, sp->inner_path, parent_dir, true);
                            }
                        }
                    }).detach();
                };
                items.push_back(std::move(extract_sel));
            }
        } else {
            if (custom_placement == nullptr) {
                ClearSelection();
            }
        }

        if (!archive_path.empty() && !parent_dir.empty()) {
            if (!items.empty()) {
                items.push_back(ui::PopupMenuItem::Separator());
            }
            ui::PopupMenuItem extract_all_sub{};
            extract_all_sub.label = is_en
                ? (L"Extract all to \"" + archive_fs.stem().wstring() + L"\\\"")
                : (ZhUiC(L"全部解压到 \"") + archive_fs.stem().wstring() + L"\\\"");
            extract_all_sub.on_invoke = [archive_path, extract_named_dir, on_nav = on_navigate_folder_]() {
                std::thread([archive_path, extract_named_dir]() {
                    (void)ZipArchiveReader::ExtractToDirectory(archive_path, L"", extract_named_dir, false);
                }).detach();
                (void)on_nav;
            };
            items.push_back(std::move(extract_all_sub));

            ui::PopupMenuItem extract_all_here{};
            extract_all_here.label = is_en ? L"Extract all to parent folder" : ZhUiC(L"全部解压到当前目录");
            extract_all_here.on_invoke = [archive_path, parent_dir]() {
                std::thread([archive_path, parent_dir]() {
                    (void)ZipArchiveReader::ExtractToDirectory(archive_path, L"", parent_dir, false);
                }).detach();
            };
            items.push_back(std::move(extract_all_here));
        }

        if (!items.empty()) {
            if (custom_placement != nullptr) {
                (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(items));
            } else {
                (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
            }
        }
        return;
    }

    if (display_index.has_value() && *display_index < snapshot_->GetVisibleCount()) {
        const DirectoryEntry& clicked = snapshot_->GetSortedEntry(*display_index);
        if (!selected_id_hashes_.contains(clicked.id_hash)) {
            selected_id_hashes_.clear();
            selected_id_hashes_.insert(clicked.id_hash);
            focused_display_index_ = *display_index;
            selection_anchor_index_ = *display_index;
            NotifySelectionChanged();
            Invalidate();
        }

        const std::vector<std::wstring> selected_paths = GetSelectedPaths();
        if (context_menu_host_ != nullptr && !selected_paths.empty()) {
            if (custom_placement != nullptr) {
                auto items = context_menu_host_->BuildItemContextMenuItems(
                    hwnd, screen_pt, selected_paths, cbs);
                if (!items.empty()) {
                    (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(items));
                }
            } else {
                context_menu_host_->ShowItemContextMenu(
                    hwnd,
                    screen_pt,
                    selected_paths,
                    cbs);
            }
        }
    } else {
        // Blank folder background right-click menu
        if (custom_placement == nullptr) {
            ClearSelection();
        }
        if (context_menu_host_ != nullptr) {
            shell_view::BackgroundViewMenuState bg_state{};
            bg_state.is_desktop_background = false;
            bg_state.is_details_view = (view_mode_ == FileExplorerViewMode::Details);
            bg_state.icon_size_tier = MapViewModeToIconTier(view_mode_);
            bg_state.show_command_bar = is_command_bar_visible_ ? is_command_bar_visible_() : true;
            bg_state.show_nav_pane = is_nav_pane_visible_ ? is_nav_pane_visible_() : true;
            bg_state.sort_field = snapshot_->sort_field;
            bg_state.sort_ascending = snapshot_->sort_ascending;
            bg_state.is_cloud_sync_scope = snapshot_->is_cloud_sync_scope;

            std::wstring physical_dir = snapshot_->folder_path;
            if (physical_dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
                physical_dir = desktop_model_->GetPersonalDesktopPath().wstring();
            }

            if (custom_placement != nullptr) {
                auto items = context_menu_host_->BuildBackgroundContextMenuItems(
                    hwnd, screen_pt, physical_dir, bg_state, cbs);
                if (!items.empty()) {
                    (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(items));
                }
            } else {
                context_menu_host_->ShowBackgroundContextMenu(
                    hwnd,
                    screen_pt,
                    physical_dir,
                    bg_state,
                    cbs);
            }
        }
    }
}

void FileListViewport::OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement) {
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }
    if (!snapshot_) {
        auto empty_snap = std::make_shared<DirectorySnapshot>();
        empty_snap->status = EnumerationStatus::Empty;
        snapshot_ = std::move(empty_snap);
    }

    std::optional<size_t> target_idx;
    if (!selected_id_hashes_.empty()) {
        if (focused_display_index_.has_value() &&
            *focused_display_index_ < snapshot_->GetVisibleCount() &&
            selected_id_hashes_.contains(snapshot_->GetSortedEntry(*focused_display_index_).id_hash)) {
            target_idx = *focused_display_index_;
        } else {
            for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
                if (selected_id_hashes_.contains(snapshot_->GetSortedEntry(i).id_hash)) {
                    target_idx = i;
                    break;
                }
            }
        }
    }
    ui::MouseEvent dummy_ev{};
    HandleItemContextMenu(target_idx, dummy_ev, &placement);
}

// ============================================================================
// Selection, File Operations & Keyboard Navigation
// ============================================================================

void FileListViewport::SelectAll() {
    CancelSlowRenameTimer();
    if (!snapshot_) {
        return;
    }
    const size_t vis_count = snapshot_->GetVisibleCount();
    selected_id_hashes_.clear();
    selected_id_hashes_.reserve(vis_count);
    uint64_t total_bytes = 0;
    for (size_t i = 0; i < vis_count; ++i) {
        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
        selected_id_hashes_.insert(e.id_hash);
        if (!e.is_directory) {
            total_bytes += e.file_size;
        }
    }
    cached_selected_files_bytes_ = total_bytes;
    selection_summary_cache_valid_ = true;
    shift_range_active_ = false;
    if (vis_count > 0 && !focused_display_index_.has_value()) {
        focused_display_index_ = 0;
    }
    NotifySelectionChanged();
    Invalidate();
}

void FileListViewport::ClearSelection() {
    CancelSlowRenameTimer();
    last_selected_click_hash_ = 0;
    last_selected_click_down_tick_ms_ = 0;
    shift_range_active_ = false;
    if (!selected_id_hashes_.empty()) {
        selected_id_hashes_.clear();
        cached_selected_files_bytes_ = 0;
        selection_summary_cache_valid_ = true;
        NotifySelectionChanged();
        Invalidate();
    }
}

void FileListViewport::InvertSelection() {
    CancelSlowRenameTimer();
    if (!snapshot_) {
        return;
    }
    const size_t vis_count = snapshot_->GetVisibleCount();
    if (vis_count == 0) {
        return;
    }
    std::unordered_set<uint64_t> next_selected;
    next_selected.reserve(vis_count > selected_id_hashes_.size() ? (vis_count - selected_id_hashes_.size()) : 0);
    uint64_t total_bytes = 0;
    for (size_t i = 0; i < vis_count; ++i) {
        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
        if (!selected_id_hashes_.contains(e.id_hash)) {
            next_selected.insert(e.id_hash);
            if (!e.is_directory) {
                total_bytes += e.file_size;
            }
        }
    }
    selected_id_hashes_ = std::move(next_selected);
    cached_selected_files_bytes_ = total_bytes;
    selection_summary_cache_valid_ = true;
    last_selected_click_hash_ = 0;
    last_selected_click_down_tick_ms_ = 0;
    shift_range_active_ = false;
    NotifySelectionChanged();
    Invalidate();
}

std::vector<std::wstring> FileListViewport::GetSelectedPaths() const {
    std::vector<std::wstring> out;
    if (!snapshot_ || selected_id_hashes_.empty()) {
        return out;
    }
    out.reserve(selected_id_hashes_.size());
    for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
        if (selected_id_hashes_.contains(e.id_hash)) {
            out.emplace_back(e.full_path);
        }
    }
    return out;
}

ViewportSelectionSummary FileListViewport::ComputeSelectionSummary() const {
    ViewportSelectionSummary sum{};
    if (!snapshot_) {
        return sum;
    }
    const size_t vis_count = snapshot_->GetVisibleCount();
    sum.total_items = vis_count;
    if (selected_id_hashes_.empty()) {
        return sum;
    }
    // O(1) fast path for single-selected focused item (common click/arrow-key case)
    if (selected_id_hashes_.size() == 1u &&
        focused_display_index_.has_value() &&
        *focused_display_index_ < vis_count) {
        const DirectoryEntry& focused = snapshot_->GetSortedEntry(*focused_display_index_);
        if (selected_id_hashes_.contains(focused.id_hash)) {
            sum.selected_count = 1u;
            sum.selected_files_bytes = focused.is_directory ? 0ULL : focused.file_size;
            sum.single_selected_path = std::wstring(focused.full_path);
            sum.single_selected_is_directory = focused.is_directory;
            return sum;
        }
    }
    // O(1) fast path when incremental byte cache is valid for multi-selection (SelectAll / Marquee / Shift-Arrow)
    if (selection_summary_cache_valid_ && selected_id_hashes_.size() > 1u) {
        sum.selected_count = selected_id_hashes_.size();
        sum.selected_files_bytes = cached_selected_files_bytes_;
        return sum;
    }
    for (size_t i = 0; i < vis_count; ++i) {
        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
        if (selected_id_hashes_.contains(e.id_hash)) {
            ++sum.selected_count;
            // Sum only selected files' bytes, never recursively scan folders!
            if (!e.is_directory) {
                sum.selected_files_bytes += e.file_size;
            }
            if (sum.selected_count == 1) {
                sum.single_selected_path = std::wstring(e.full_path);
                sum.single_selected_is_directory = e.is_directory;
            } else {
                sum.single_selected_path.clear();
                sum.single_selected_is_directory = false;
            }
        }
    }
    const_cast<FileListViewport*>(this)->cached_selected_files_bytes_ = sum.selected_files_bytes;
    const_cast<FileListViewport*>(this)->selection_summary_cache_valid_ = true;
    return sum;
}

void FileListViewport::NotifySelectionChanged() {
    if (on_selection_summary_) {
        on_selection_summary_(ComputeSelectionSummary());
    }
}

void FileListViewport::CommitInlineRenameIfActive() {
    if (rename_controller_.IsRenaming()) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        rename_controller_.CommitCurrentRename();
    }
}

RectF FileListViewport::ComputeInlineRenameEditBoundsLocal(size_t display_index) const noexcept {
    if (!viewport_) {
        return {};
    }
    const RectF item_rc = viewport_->GetItemViewportLocalRect(display_index);
    const float sb_reserve =
        (viewport_->GetVerticalScrollBar() && viewport_->GetVerticalScrollBar()->IsScrollable())
            ? ui::ScrollBarControl::kTrackSlotThicknessDip
            : 4.0f;
    if (view_mode_ == FileExplorerViewMode::Details) {
        const float max_right = (std::max)(16.0f, GetBounds().Width() - sb_reserve - 4.0f);
        const float left = std::clamp(
            GetDetailsTextLeftOffsetDip() - horizontal_scroll_dip_ - 4.0f,
            8.0f,
            (std::max)(8.0f, max_right - 24.0f));
        const float col_right = columns_.col_name_width_dip - horizontal_scroll_dip_ - 4.0f;
        const float right = std::clamp(col_right, (std::min)(max_right, left + 24.0f), max_right);
        return RectF::FromXYWH(
            left,
            item_rc.top + 2.0f,
            (std::max)(24.0f, right - left),
            item_rc.Height() - 4.0f);
    }
    const float icon_h = shell_view::GetIconTierBaseDip(MapViewModeToIconTier(view_mode_));
    const RectF vp_bounds = viewport_->GetBounds();
    const float max_right = (std::max)(26.0f, vp_bounds.Width() - sb_reserve - 2.0f);
    const float left = std::clamp(item_rc.left, 2.0f, (std::max)(2.0f, max_right - 24.0f));
    const float width = (std::max)(24.0f, (std::min)(item_rc.right, max_right) - left);
    float edit_top = item_rc.top + icon_h + 7.0f;
    if (vp_bounds.bottom > 26.0f && edit_top + 22.0f > vp_bounds.bottom - 2.0f) {
        edit_top = (std::max)(2.0f, vp_bounds.bottom - 24.0f);
    }
    return RectF::FromXYWH(
        left,
        edit_top,
        width,
        22.0f);
}

bool FileListViewport::BeginInlineRenameFocusedItem() {
    CancelSlowRenameTimer();
    pending_batch_rename_paths_.clear();
    suppress_next_tab_rename_advance_ = false;
    if (!snapshot_ || snapshot_->is_zip_archive_view || snapshot_->is_read_only_volume ||
        snapshot_->GetVisibleCount() == 0) {
        return false;
    }
    if (snapshot_->is_portable_device_view && selected_id_hashes_.size() > 1) {
        return false;
    }
    if ((!focused_display_index_.has_value() ||
         *focused_display_index_ >= snapshot_->GetVisibleCount() ||
         (!selected_id_hashes_.empty() &&
          !selected_id_hashes_.contains(snapshot_->GetSortedEntry(*focused_display_index_).id_hash))) &&
        !selected_id_hashes_.empty()) {
        for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
            if (selected_id_hashes_.contains(snapshot_->GetSortedEntry(i).id_hash)) {
                focused_display_index_ = i;
                break;
            }
        }
    }
    if (!focused_display_index_.has_value() ||
        *focused_display_index_ >= snapshot_->GetVisibleCount()) {
        return false;
    }
    const size_t idx = *focused_display_index_;
    if (viewport_) {
        viewport_->EnsureItemVisible(idx, false);
    }
    if (view_mode_ == FileExplorerViewMode::Details && horizontal_scroll_dip_ > 0.5f) {
        horizontal_scroll_dip_ = 0.0f;
        h_smooth_scroll_.Cancel(GetHost(), 0.0f);
        if (h_scrollbar_) {
            h_scrollbar_->SetScrollOffset(0.0f);
        }
        Invalidate();
    }
    const DirectoryEntry& entry = snapshot_->GetSortedEntry(idx);
    if (entry.full_path.starts_with(L"shell:") || entry.full_path.starts_with(L"::{")) {
        return false;
    }

    // Capture ordered multi-select batch (focused item first, then remaining selected items in display order)
    const std::wstring full_p(entry.full_path);
    if (!snapshot_->is_portable_device_view && selected_id_hashes_.size() > 1 &&
        selected_id_hashes_.contains(entry.id_hash)) {
        std::vector<std::wstring> batch_paths;
        batch_paths.reserve(selected_id_hashes_.size());
        batch_paths.push_back(full_p);
        for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
            if (i == idx) {
                continue;
            }
            const DirectoryEntry& other = snapshot_->GetSortedEntry(i);
            if (!selected_id_hashes_.contains(other.id_hash)) {
                continue;
            }
            if (other.full_path.empty() ||
                other.full_path.starts_with(L"shell:") ||
                other.full_path.starts_with(L"::{")) {
                continue;
            }
            batch_paths.emplace_back(other.full_path);
        }
        if (batch_paths.size() > 1) {
            pending_batch_rename_paths_ = std::move(batch_paths);
        }
    }

    // Force PreviewPaneHost::Unload() before starting F2 rename!
    if (on_before_file_mutation_) {
        if (!pending_batch_rename_paths_.empty()) {
            on_before_file_mutation_(pending_batch_rename_paths_);
        } else {
            on_before_file_mutation_(std::span<const std::wstring>(&full_p, 1));
        }
    }

    shell_view::InlineRenameTarget target{};
    target.full_path_or_id = full_p;
    target.raw_file_name = std::wstring(entry.raw_name);
    target.edit_bounds_dip = ComputeInlineRenameEditBoundsLocal(idx);
    target.is_directory = entry.is_directory;
    if (view_mode_ != FileExplorerViewMode::Details) {
        const float vp_bottom =
            viewport_ ? viewport_->GetBounds().bottom : GetLocalBounds().bottom;
        const float avail_h = vp_bottom - target.edit_bounds_dip.top - 4.0f;
        target.max_edit_height_dip = std::clamp(avail_h, 22.0f, 118.0f);
        target.multiline_icon_mode = true;
    }
    return rename_controller_.BeginRename(target, this);
}

void FileListViewport::CreateNewFolderInCurrentDirectory() {
    if (!snapshot_ || snapshot_->is_zip_archive_view || snapshot_->is_read_only_volume) {
        return;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const std::wstring default_name = is_en ? L"New folder" : ZhUiC(L"新建文件夹");

    if (snapshot_->is_portable_device_view) {
        if (snapshot_->is_portable_device_root) {
            return;
        }
        const std::wstring dir = snapshot_->folder_path;
        const auto alive = alive_token_;
        auto ev_bus = event_bus_;
        auto create_task = [this, alive, ev_bus, dir, default_name]() {
            const auto res = shell_view::PortableDeviceManager::CreateFolder(dir, default_name);
            if (!res.succeeded || !alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            const std::wstring created = res.created_or_renamed_path;
            auto post_fn = [this, alive, dir, created]() {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (!snapshot_ || !shell_view::ArePathsEqualCaseAware(snapshot_->folder_path, dir)) {
                    return;
                }
                if (!created.empty()) {
                    pending_auto_rename_created_path_ = created;
                }
                if (on_refresh_requested_) {
                    on_refresh_requested_();
                }
            };
            if (ev_bus != nullptr) {
                ev_bus->PostCallbackToMainThread(std::move(post_fn));
            }
        };
        if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
            thread_pool_->SubmitMta(std::move(create_task));
        } else {
            std::thread(std::move(create_task)).detach();
        }
        return;
    }

    if (file_op_engine_ == nullptr) {
        return;
    }
    std::wstring dir = snapshot_->folder_path;
    if (dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
        dir = desktop_model_->GetPersonalDesktopPath().wstring();
    }
    if (dir.empty() || dir.starts_with(L"shell:") || dir.starts_with(L"::{") ||
        shell_view::IsUncHostRootPath(dir)) {
        return;
    }

    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;

    const auto alive = alive_token_;
    file_op_engine_->CreateNewItemAsync(
        dir,
        default_name,
        true,
        hwnd,
        [this, alive](const Result<shell_view::FileOperationOutcome>& res) {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (res.IsOk() && !res.Value().created_or_affected_paths.empty()) {
                pending_auto_rename_created_path_ = res.Value().created_or_affected_paths.front();
                if (on_refresh_requested_) {
                    on_refresh_requested_();
                }
            }
        });
}

void FileListViewport::CreateNewFileInCurrentDirectory(std::wstring default_file_name) {
    if (!snapshot_ || snapshot_->is_zip_archive_view || snapshot_->is_portable_device_view ||
        snapshot_->is_read_only_volume ||
        file_op_engine_ == nullptr || default_file_name.empty()) {
        return;
    }
    std::wstring dir = snapshot_->folder_path;
    if (dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
        dir = desktop_model_->GetPersonalDesktopPath().wstring();
    }
    if (dir.empty() || dir.starts_with(L"shell:") || dir.starts_with(L"::{") ||
        shell_view::IsUncHostRootPath(dir)) {
        return;
    }

    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const auto alive = alive_token_;
    file_op_engine_->CreateNewItemAsync(
        dir,
        std::move(default_file_name),
        false,
        hwnd,
        [this, alive](const Result<shell_view::FileOperationOutcome>& res) {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (res.IsOk() && !res.Value().created_or_affected_paths.empty()) {
                pending_auto_rename_created_path_ = res.Value().created_or_affected_paths.front();
                if (on_refresh_requested_) {
                    on_refresh_requested_();
                }
            }
        });
}

void FileListViewport::LaunchNewShortcutWizardInCurrentDirectory() {
    if (!snapshot_ || snapshot_->is_zip_archive_view || snapshot_->is_portable_device_view ||
        snapshot_->is_read_only_volume) {
        return;
    }
    std::wstring dir = os::FileSystemUtils::StripExtendedLengthPrefix(snapshot_->folder_path);
    if (dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
        dir = desktop_model_->GetPersonalDesktopPath().wstring();
    }
    if (dir.empty() || dir.starts_with(L"shell:") || dir.starts_with(L"::{") ||
        shell_view::IsUncHostRootPath(dir)) {
        return;
    }
    std::wstring wizard_target = dir;
    if (wizard_target.back() != L'\\') {
        wizard_target.push_back(L'\\');
    }
    os::LaunchRequest req{};
    req.kind = os::LaunchTargetKind::Win32App;
    req.target = L"rundll32.exe";
    req.arguments = L"appwiz.cpl,NewLinkHere " + wizard_target;
    req.working_dir = dir;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

std::vector<ui::PopupMenuItem> FileListViewport::BuildNewItemMenuItems() {
    if (!snapshot_ || snapshot_->is_zip_archive_view ||
        snapshot_->is_read_only_volume || snapshot_->is_search_result) {
        return {};
    }
    if (snapshot_->is_portable_device_view) {
        if (snapshot_->is_portable_device_root) {
            return {};
        }
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        ui::PopupMenuItem folder_it{};
        folder_it.label = is_en ? L"Folder" : ZhUiC(L"文件夹");
        folder_it.icon = core::FluentIconGlyph::Folder;
        folder_it.on_invoke = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                static_cast<FileListViewport*>(locked.get())->CreateNewFolderInCurrentDirectory();
            }
        };
        return {std::move(folder_it)};
    }
    if (context_menu_host_ == nullptr) {
        return {};
    }
    std::wstring dir = os::FileSystemUtils::StripExtendedLengthPrefix(snapshot_->folder_path);
    if (dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
        dir = desktop_model_->GetPersonalDesktopPath().wstring();
    }
    if (dir.empty() || dir.starts_with(L"shell:") || dir.starts_with(L"::{") ||
        shell_view::IsUncHostRootPath(dir)) {
        return {};
    }
    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    auto on_created = [weak_self](const std::wstring& created_path) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<FileListViewport*>(locked.get());
            self->pending_auto_rename_created_path_ = created_path;
            if (self->on_refresh_requested_) {
                self->on_refresh_requested_();
            }
        }
    };
    return context_menu_host_->BuildNewSubmenuItems(hwnd, dir, std::move(on_created));
}

void FileListViewport::CopySelectedToClipboard(bool is_cut) {
    if (file_op_engine_ == nullptr) {
        return;
    }
    if (snapshot_ &&
        (shell_view::IsLinuxWslRootPath(snapshot_->folder_path) ||
         shell_view::IsUncHostRootPath(snapshot_->folder_path))) {
        return;
    }
    if (is_cut && snapshot_ && snapshot_->is_read_only_volume) {
        return;
    }
    std::vector<std::wstring> paths = GetSelectedPaths();
    std::erase_if(paths, [](const std::wstring& p) {
        return shell_view::IsLinuxWslRootPath(p) ||
               shell_view::IsLinuxWslDistroRootPath(p) ||
               shell_view::IsUncHostRootPath(p) ||
               shell_view::IsUncShareRootPath(p);
    });
    if (!paths.empty()) {
        if (snapshot_ && snapshot_->is_portable_device_view) {
            if (is_cut || snapshot_->is_portable_device_root) {
                return;
            }
            const auto alive = alive_token_;
            auto ev_bus = event_bus_;
            HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
            auto copy_task = [this, alive, ev_bus, hwnd, paths = std::move(paths)]() {
                const std::vector<std::wstring> staged =
                    shell_view::PortableDeviceManager::ExtractVirtualPathsToTempStage(paths);
                if (staged.empty() || !alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                auto post_fn = [this, alive, hwnd, staged]() {
                    if (!alive || !alive->load(std::memory_order_acquire) || file_op_engine_ == nullptr) {
                        return;
                    }
                    const HWND valid_hwnd = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                    (void)file_op_engine_->WriteFilesToClipboard(staged, false, valid_hwnd);
                    Invalidate();
                };
                if (ev_bus != nullptr) {
                    ev_bus->PostCallbackToMainThread(std::move(post_fn));
                }
            };
            if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
                thread_pool_->SubmitMta(std::move(copy_task));
            } else {
                std::thread(std::move(copy_task)).detach();
            }
            return;
        }
        if (snapshot_ && snapshot_->is_zip_archive_view) {
            const std::vector<std::wstring> staged =
                ZipArchiveReader::ExtractVirtualPathsToTempStage(paths);
            if (!staged.empty()) {
                HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
                (void)file_op_engine_->WriteFilesToClipboard(staged, false, hwnd);
                Invalidate();
            }
            return;
        }
        if (is_cut && on_before_file_mutation_) {
            on_before_file_mutation_(paths);
        }
        HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
        (void)file_op_engine_->WriteFilesToClipboard(paths, is_cut, hwnd);
        Invalidate();
    }
}

void FileListViewport::PasteFromClipboardIntoCurrentDirectory() {
    if (!snapshot_ || snapshot_->is_zip_archive_view || snapshot_->is_read_only_volume ||
        file_op_engine_ == nullptr) {
        return;
    }
    if (snapshot_->is_portable_device_view) {
        if (snapshot_->is_portable_device_root) {
            return;
        }
        std::vector<std::wstring> local_paths;
        HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
        if (::OpenClipboard(hwnd) != FALSE) {
            if (HANDLE hDrop = ::GetClipboardData(CF_HDROP); hDrop != nullptr) {
                const HDROP drop = static_cast<HDROP>(hDrop);
                const UINT file_count = ::DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
                local_paths.reserve(file_count);
                for (UINT i = 0; i < file_count; ++i) {
                    const UINT len = ::DragQueryFileW(drop, i, nullptr, 0);
                    if (len == 0) continue;
                    std::wstring p(len + 1, L'\0');
                    const UINT copied = ::DragQueryFileW(drop, i, p.data(), len + 1);
                    if (copied > 0) {
                        p.resize(copied);
                        if (!shell_view::PortableDeviceManager::IsPortableDevicePath(p)) {
                            local_paths.push_back(std::move(p));
                        }
                    }
                }
            }
            ::CloseClipboard();
        }
        if (local_paths.empty()) {
            return;
        }
        const std::wstring dest_dir = snapshot_->folder_path;
        const auto alive = alive_token_;
        auto ev_bus = event_bus_;
        auto upload_task = [this, alive, ev_bus, local_paths = std::move(local_paths), dest_dir]() {
            const auto res =
                shell_view::PortableDeviceManager::UploadLocalPathsToDirectory(local_paths, dest_dir);
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (res.items_processed > 0 && ev_bus != nullptr) {
                ev_bus->PostCallbackToMainThread([this, alive, dest_dir]() {
                    if (alive && alive->load(std::memory_order_acquire) &&
                        snapshot_ && shell_view::ArePathsEqualCaseAware(snapshot_->folder_path, dest_dir) &&
                        on_refresh_requested_) {
                        on_refresh_requested_();
                    }
                });
            }
        };
        if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
            thread_pool_->SubmitMta(std::move(upload_task));
        } else {
            std::thread(std::move(upload_task)).detach();
        }
        return;
    }
    std::wstring dir = snapshot_->folder_path;
    if (dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
        dir = desktop_model_->GetPersonalDesktopPath().wstring();
    }
    if (dir.empty() || dir.starts_with(L"shell:") || dir.starts_with(L"::{") ||
        shell_view::IsUncHostRootPath(dir)) {
        return;
    }
    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const auto alive = alive_token_;
    (void)file_op_engine_->PasteFilesFromClipboardAsync(
        dir,
        hwnd,
        [this, alive](const Result<shell_view::FileOperationOutcome>& res) {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (res.IsOk() && !res.Value().created_or_affected_paths.empty()) {
                SelectAndScrollToPaths(res.Value().created_or_affected_paths, false);
            }
            if (on_refresh_requested_) {
                on_refresh_requested_();
            }
        });
}

void FileListViewport::CopySelectedPathsAsQuotedText() {
    const auto paths = GetSelectedPaths();
    if (!paths.empty()) {
        HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
        (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(paths, hwnd);
    }
}

void FileListViewport::CopyCurrentFolderPathAsQuotedText() {
    if (!snapshot_) {
        return;
    }
    std::wstring dir = os::FileSystemUtils::StripExtendedLengthPrefix(snapshot_->folder_path);
    if (dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
        dir = desktop_model_->GetPersonalDesktopPath().wstring();
    }
    if (dir.empty() || dir.starts_with(L"shell:") || dir.starts_with(L"::{")) {
        return;
    }
    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const std::vector<std::wstring> single{dir};
    (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(single, hwnd);
}

void FileListViewport::DeleteSelectedItems(bool permanent) {
    if (!snapshot_ || snapshot_->is_zip_archive_view || snapshot_->is_read_only_volume) {
        return;
    }
    const auto paths = GetSelectedPaths();
    if (paths.empty()) {
        return;
    }
    if (snapshot_->is_portable_device_view) {
        if (snapshot_->is_portable_device_root) {
            return;
        }
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
        const std::wstring title = is_en ? L"Delete from portable device" : ZhUiC(L"从便携设备删除");
        const std::wstring prompt = is_en
            ? (paths.size() == 1
                   ? L"Are you sure you want to permanently delete this item from the device?"
                   : (L"Are you sure you want to permanently delete these " + std::to_wstring(paths.size()) + L" items from the device?"))
            : (paths.size() == 1
                   ? std::wstring(ZhUiC(L"确定要从便携设备永久删除此项吗？此操作无法撤消。"))
                   : (std::wstring(ZhUiC(L"确定要从便携设备永久删除这 ")) + std::to_wstring(paths.size()) + std::wstring(ZhUiC(L" 项吗？此操作无法撤消。"))));
        if (::MessageBoxW(hwnd, prompt.c_str(), title.c_str(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        const std::wstring origin_dir = snapshot_->folder_path;
        const auto alive = alive_token_;
        auto ev_bus = event_bus_;
        auto del_task = [this, alive, ev_bus, origin_dir, paths]() {
            const auto res = shell_view::PortableDeviceManager::DeleteObjects(paths);
            if (res.items_processed > 0 && alive && alive->load(std::memory_order_acquire) && ev_bus != nullptr) {
                ev_bus->PostCallbackToMainThread([this, alive, origin_dir]() {
                    if (alive && alive->load(std::memory_order_acquire) &&
                        snapshot_ && shell_view::ArePathsEqualCaseAware(snapshot_->folder_path, origin_dir) &&
                        on_refresh_requested_) {
                        on_refresh_requested_();
                    }
                });
            }
        };
        if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
            thread_pool_->SubmitMta(std::move(del_task));
        } else {
            std::thread(std::move(del_task)).detach();
        }
        return;
    }
    if (file_op_engine_ == nullptr) {
        return;
    }
    // Synchronously unload IPreviewHandler file lock BEFORE deleting!
    if (on_before_file_mutation_) {
        on_before_file_mutation_(paths);
    }
    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const auto alive = alive_token_;
    const bool capture_affected_paths = snapshot_->is_search_result;
    file_op_engine_->DeleteItemsAsync(
        paths,
        permanent,
        hwnd,
        [this, alive](const Result<shell_view::FileOperationOutcome>& res) {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (snapshot_ && snapshot_->is_search_result && res.IsOk() &&
                !res.Value().created_or_affected_paths.empty()) {
                std::unordered_set<uint64_t> deleted_hashes;
                deleted_hashes.reserve(res.Value().created_or_affected_paths.size());
                for (const auto& dp : res.Value().created_or_affected_paths) {
                    if (!dp.empty()) {
                        deleted_hashes.insert(HashNormalizedPathFnv1a64(dp));
                    }
                }
                if (!deleted_hashes.empty()) {
                    auto next_snap = std::make_shared<DirectorySnapshot>();
                    next_snap->generation_id = snapshot_->generation_id + 1;
                    next_snap->folder_path = snapshot_->folder_path;
                    next_snap->status = snapshot_->status;
                    next_snap->win32_error_code = snapshot_->win32_error_code;
                    next_snap->is_partial_progressive = snapshot_->is_partial_progressive;
                    next_snap->is_search_result = true;
                    next_snap->is_downloads_root = snapshot_->is_downloads_root;
                    next_snap->is_zip_archive_view = snapshot_->is_zip_archive_view;
                    next_snap->is_portable_device_view = snapshot_->is_portable_device_view;
                    next_snap->is_portable_device_root = snapshot_->is_portable_device_root;
                    next_snap->is_read_only_volume = snapshot_->is_read_only_volume;
                    next_snap->is_cloud_sync_scope = snapshot_->is_cloud_sync_scope;
                    next_snap->cloud_sync_provider_name = snapshot_->cloud_sync_provider_name;
                    next_snap->is_incremental_watcher_update = true;
                    next_snap->backing_arena_owner =
                        (snapshot_->string_arena.GetTotalAllocatedChars() > 0 ||
                         !snapshot_->backing_arena_owner)
                            ? snapshot_
                            : snapshot_->backing_arena_owner;
                    next_snap->entries = snapshot_->entries;
                    next_snap->sorted_indices.reserve(snapshot_->sorted_indices.size());
                    for (uint32_t raw_idx : snapshot_->sorted_indices) {
                        if (raw_idx < next_snap->entries.size() &&
                            !deleted_hashes.contains(next_snap->entries[raw_idx].id_hash)) {
                            next_snap->sorted_indices.push_back(raw_idx);
                        }
                    }
                    next_snap->sort_field = snapshot_->sort_field;
                    next_snap->sort_ascending = snapshot_->sort_ascending;
                    BindSnapshot(std::move(next_snap), true);
                }
            }
            if (on_refresh_requested_) {
                on_refresh_requested_();
            }
        },
        true,
        {},
        capture_affected_paths);
}

void FileListViewport::ShowPropertiesForSelectedOrFolder() {
    if (file_op_engine_ == nullptr || !snapshot_ || snapshot_->is_portable_device_view) {
        return;
    }
    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    auto paths = GetSelectedPaths();
    if (paths.empty()) {
        std::wstring dir = snapshot_->folder_path;
        if (dir == shell_view::kVirtualPathDesktop && desktop_model_ != nullptr) {
            dir = desktop_model_->GetPersonalDesktopPath().wstring();
        }
        if (!dir.empty() && !shell_view::IsUncHostRootPath(dir) &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(dir)) {
            paths.push_back(std::move(dir));
        }
    }
    std::erase_if(paths, [](const std::wstring& p) {
        return shell_view::IsUncHostRootPath(p) ||
               shell_view::PortableDeviceManager::IsPortableDevicePath(p);
    });
    if (!paths.empty()) {
        file_op_engine_->ShowNativePropertiesDialogAsync(std::move(paths), hwnd);
    }
}

void FileListViewport::RequestRestrictedFolderAccessAsync() {
    if (!snapshot_ || snapshot_->folder_path.empty()) {
        return;
    }

    std::wstring folder = os::FileSystemUtils::StripExtendedLengthPrefix(snapshot_->folder_path);
    if (folder.empty() || folder.starts_with(L"shell:") || folder.starts_with(L"::{")) {
        return;
    }

    // Reject embedded quotes or control characters for strict command-line safety
    for (wchar_t ch : folder) {
        if (ch < 0x20 || ch == L'"') {
            return;
        }
    }

    HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
    const auto alive = alive_token_;
    core::EventBus* const ev_bus = event_bus_;
    shell_view::FileOperationEngine* const file_op = file_op_engine_;

    auto inspect_and_grant = [this, alive, ev_bus, file_op, hwnd, folder = std::move(folder)]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        // 1. Protect TrustedInstaller-owned system folders (e.g. WindowsApps):
        // never tamper with TrustedInstaller ownership or ACLs; open native Security properties instead!
        if (IsFolderOwnedByTrustedInstaller(folder)) {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (ev_bus != nullptr) {
                const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                events::ShowMiniOsdEvent osd{};
                osd.kind = events::MiniOsdKind::ToastWarning;
                osd.durationMs = 3500;
                osd.messageText = is_en
                    ? L"Protected by TrustedInstaller; opening Security properties."
                    : ZhUiC(L"系统受保护目录（TrustedInstaller），已打开安全属性页");
                ev_bus->PostToMainThread(std::move(osd));
            }
            if (file_op != nullptr) {
                file_op->ShowNativePropertiesDialogAsync({folder}, hwnd);
            }
            return;
        }

        // 2. Grant Read & Execute (OI)(CI)(RX) directly to the current interactive user's SID
        // via icacls.exe (zero cmd.exe shell parsing, zero ownership modification!).
        const std::wstring user_sid = QueryCurrentProcessUserSidString();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        if (user_sid.empty()) {
            if (file_op != nullptr) {
                file_op->ShowNativePropertiesDialogAsync({folder}, hwnd);
            }
            return;
        }

        std::wstring safe_target = folder;
        while (safe_target.size() > 3 && safe_target.back() == L'\\') {
            safe_target.pop_back();
        }
        if (safe_target.ends_with(L'\\')) {
            safe_target.push_back(L'.');
        }

        const std::wstring icacls_exe =
            os::ProcessLauncher::ExpandEnvStrings(L"%SystemRoot%\\System32\\icacls.exe");
        const std::wstring icacls_args =
            L"\"" + safe_target + L"\" /grant *" + user_sid + L":(OI)(CI)(RX) /q";

        os::ProcessLauncher::RunAsAdminAsync(
            icacls_exe,
            icacls_args,
            [this, alive, ev_bus](const Result<os::LaunchOutcome>& res) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (!res.IsOk() || ev_bus == nullptr) {
                    return;
                }
                ev_bus->PostCallbackToMainThread([this, alive]() {
                    if (!alive || !alive->load(std::memory_order_acquire)) {
                        return;
                    }
                    if (on_refresh_requested_) {
                        on_refresh_requested_();
                    }
                });
            });
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(inspect_and_grant));
    } else {
        inspect_and_grant();
    }
}

void FileListViewport::OnKeyDown(ui::KeyEvent& event) {
    CancelSlowRenameTimer();
    if (rename_controller_.IsRenaming() && rename_controller_.HandleKeyDown(event)) {
        if (!rename_controller_.IsRenaming()) {
            last_rename_end_msg_time_ = ::GetMessageTime();
        }
        return;
    }

    const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);

    if (event.virtual_key == VK_F2 && !ctrl && !alt) {
        if (BeginInlineRenameFocusedItem()) {
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift && !ctrl && !alt)) {
        if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr && snapshot_) {
            const uint32_t dpi = GetHost()->GetDpi();
            std::optional<size_t> target_idx;
            PointF target_local_pt{24.0f, IsEffectiveDetailsView() ? (kDetailsHeaderHeightDip + 16.0f) : 24.0f};
            if (!selected_id_hashes_.empty()) {
                if (focused_display_index_.has_value() &&
                    *focused_display_index_ < snapshot_->GetVisibleCount() &&
                    selected_id_hashes_.contains(snapshot_->GetSortedEntry(*focused_display_index_).id_hash)) {
                    target_idx = *focused_display_index_;
                } else {
                    for (size_t i = 0; i < snapshot_->GetVisibleCount(); ++i) {
                        if (selected_id_hashes_.contains(snapshot_->GetSortedEntry(i).id_hash)) {
                            target_idx = i;
                            break;
                        }
                    }
                }
                if (target_idx.has_value() && viewport_) {
                    const RectF item_rc = viewport_->GetItemViewportLocalRect(*target_idx);
                    target_local_pt = PointF{item_rc.left + 32.0f, item_rc.bottom - 4.0f};
                }
            }
            const PointF win_pt = LocalToWindow(target_local_pt);
            ui::MouseEvent menu_ev{};
            menu_ev.window_pos_dip = win_pt;
            menu_ev.local_pos_dip = target_local_pt;
            (void)dpi;
            HandleItemContextMenu(target_idx, menu_ev, nullptr);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_RETURN) {
        if (alt) {
            ShowPropertiesForSelectedOrFolder();
            event.handled = true;
            return;
        }
        SidebarOpenDisposition disp = SidebarOpenDisposition::CurrentTab;
        if (shift) disp = SidebarOpenDisposition::NewWindow;
        else if (ctrl) disp = SidebarOpenDisposition::NewBackgroundTab;

        if (snapshot_ && selected_id_hashes_.size() > 1) {
            std::vector<size_t> selected_indices;
            selected_indices.reserve((std::min)(selected_id_hashes_.size(), size_t{16}));
            for (size_t i = 0; i < snapshot_->GetVisibleCount() && selected_indices.size() < 16; ++i) {
                if (selected_id_hashes_.contains(snapshot_->GetSortedEntry(i).id_hash)) {
                    selected_indices.push_back(i);
                }
            }
            if (!selected_indices.empty()) {
                // Capture entries before invoking so navigating a folder does not invalidate snapshot_
                struct PendingActivate {
                    std::wstring path;
                    bool is_dir = false;
                    bool is_shortcut = false;
                    shell_view::ShellItemKind kind = shell_view::ShellItemKind::File;
                };
                std::vector<PendingActivate> pending;
                pending.reserve(selected_indices.size());
                const std::wstring work_dir = snapshot_->folder_path;
                for (size_t idx : selected_indices) {
                    const DirectoryEntry& e = snapshot_->GetSortedEntry(idx);
                    pending.push_back(PendingActivate{
                        std::wstring(e.full_path), e.is_directory, e.is_shortcut, e.kind});
                }
                bool opened_first_dir = false;
                for (const auto& item : pending) {
                    if (item.is_dir) {
                        const SidebarOpenDisposition dir_disp =
                            (opened_first_dir && disp == SidebarOpenDisposition::CurrentTab)
                                ? SidebarOpenDisposition::NewBackgroundTab
                                : disp;
                        opened_first_dir = true;
                        if (item.kind == shell_view::ShellItemKind::VirtualNetwork && desktop_model_ != nullptr) {
                            (void)desktop_model_->OpenPathOrVirtualNode(
                                item.path, dir_disp == SidebarOpenDisposition::NewWindow);
                        } else if (on_navigate_folder_) {
                            on_navigate_folder_(item.path, dir_disp);
                        }
                    } else if (snapshot_ && snapshot_->is_portable_device_view) {
                        const auto sort_field = ToLauncherSortField(snapshot_->sort_field);
                        const bool sort_asc = snapshot_->sort_ascending;
                        std::wstring wpd_path = item.path;
                        auto open_task = [wpd_path = std::move(wpd_path), sort_field, sort_asc]() {
                            const std::wstring extracted =
                                shell_view::PortableDeviceManager::ExtractVirtualFileToTemp(wpd_path);
                            if (!extracted.empty()) {
                                os::LaunchRequest req{};
                                req.target = extracted;
                                req.working_dir = std::filesystem::path(extracted).parent_path().wstring();
                                req.kind = os::LaunchTargetKind::Win32App;
                                req.folder_sort_field = sort_field;
                                req.folder_sort_ascending = sort_asc;
                                os::ProcessLauncher::LaunchAsync(std::move(req));
                            }
                        };
                        if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
                            thread_pool_->SubmitMta(std::move(open_task));
                        } else {
                            std::thread(std::move(open_task)).detach();
                        }
                    } else if (snapshot_ && snapshot_->is_zip_archive_view) {
                        if (const auto sp = ZipArchiveReader::SplitZipVirtualPath(item.path);
                            sp && !sp->inner_path.empty()) {
                            const auto sort_field = ToLauncherSortField(snapshot_->sort_field);
                            const bool sort_asc = snapshot_->sort_ascending;
                            std::thread([archive = sp->archive_path, inner = sp->inner_path, sort_field, sort_asc]() {
                                const std::wstring extracted =
                                    ZipArchiveReader::ExtractVirtualFileToTemp(archive, inner);
                                if (!extracted.empty()) {
                                    os::LaunchRequest req{};
                                    req.target = extracted;
                                    req.working_dir = std::filesystem::path(extracted).parent_path().wstring();
                                    req.kind = os::LaunchTargetKind::Win32App;
                                    req.folder_sort_field = sort_field;
                                    req.folder_sort_ascending = sort_asc;
                                    os::ProcessLauncher::LaunchAsync(std::move(req));
                                }
                            }).detach();
                        }
                    } else if (ZipArchiveReader::HasZipExtension(item.path) &&
                               ZipArchiveReader::ShouldBrowseZipInLiteShell()) {
                        const SidebarOpenDisposition dir_disp =
                            (opened_first_dir && disp == SidebarOpenDisposition::CurrentTab)
                                ? SidebarOpenDisposition::NewBackgroundTab
                                : disp;
                        opened_first_dir = true;
                        if (on_navigate_folder_) {
                            on_navigate_folder_(item.path, dir_disp);
                        }
                    } else if (desktop_model_ != nullptr && item.is_shortcut) {
                        (void)desktop_model_->OpenPathOrVirtualNode(
                            item.path, disp == SidebarOpenDisposition::NewWindow);
                    } else {
                        os::LaunchRequest req{};
                        req.target = item.path;
                        req.working_dir = work_dir;
                        req.kind = os::LaunchTargetKind::Win32App;
                        if (snapshot_) {
                            req.folder_sort_field = ToLauncherSortField(snapshot_->sort_field);
                            req.folder_sort_ascending = snapshot_->sort_ascending;
                        }
                        os::ProcessLauncher::LaunchAsync(std::move(req));
                    }
                }
                event.handled = true;
            }
            return;
        }

        if (focused_display_index_.has_value()) {
            ActivateEntryAtIndex(*focused_display_index_, disp);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_DELETE) {
        DeleteSelectedItems(shift);
        event.handled = true;
        return;
    }

    if (ctrl && shift) {
        if (event.virtual_key == 'N') {
            CreateNewFolderInCurrentDirectory();
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'C') {
            CopySelectedPathsAsQuotedText();
            event.handled = true;
            return;
        }
        // Ctrl+Shift+E toggles file extensions; Ctrl+Shift+H toggles hidden files
        if ((event.virtual_key == 'E' || event.virtual_key == 'H') && config_center_ != nullptr) {
            const auto cfg = config_center_->GetConfig().file_manager;
            const bool next_ext = (event.virtual_key == 'E') ? !cfg.show_file_extensions : cfg.show_file_extensions;
            const bool next_hid = (event.virtual_key == 'H') ? !cfg.show_hidden_files : cfg.show_hidden_files;
            (void)config_center_->UpdateShellViewOptions(next_ext, next_hid, cfg.show_super_hidden_files);
            event.handled = true;
            return;
        }
    }

    if (ctrl && !shift && !alt) {
        if (event.virtual_key == 'A') {
            SelectAll();
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'C') {
            CopySelectedToClipboard(false);
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'X') {
            CopySelectedToClipboard(true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'V') {
            PasteFromClipboardIntoCurrentDirectory();
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'Z' && file_op_engine_ != nullptr) {
            HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
            file_op_engine_->UndoLastAsync(hwnd);
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'Y' && file_op_engine_ != nullptr) {
            HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
            file_op_engine_->RedoLastAsync(hwnd);
            event.handled = true;
            return;
        }
    }

    // Space toggles selection of the focused item (works seamlessly with checkboxes & Ctrl+Arrow)
    if (!alt && event.virtual_key == VK_SPACE && snapshot_ && snapshot_->GetVisibleCount() > 0) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        const size_t count = snapshot_->GetVisibleCount();
        const auto prev_focused = focused_display_index_;
        const size_t prev_sel_count = selected_id_hashes_.size();
        const float prev_scroll_y = viewport_ ? viewport_->GetScrollOffsetY() : 0.0f;
        const size_t idx = (focused_display_index_.has_value() && *focused_display_index_ < count)
            ? *focused_display_index_
            : 0;
        const DirectoryEntry& sp_entry = snapshot_->GetSortedEntry(idx);
        const uint64_t hash = sp_entry.id_hash;
        shift_range_active_ = false;
        if (selected_id_hashes_.contains(hash)) {
            selected_id_hashes_.erase(hash);
            if (selection_summary_cache_valid_ && !sp_entry.is_directory) {
                cached_selected_files_bytes_ = (cached_selected_files_bytes_ >= sp_entry.file_size)
                    ? (cached_selected_files_bytes_ - sp_entry.file_size)
                    : 0;
            }
        } else {
            selected_id_hashes_.insert(hash);
            if (selection_summary_cache_valid_ && !sp_entry.is_directory) {
                cached_selected_files_bytes_ += sp_entry.file_size;
            }
        }
        focused_display_index_ = idx;
        selection_anchor_index_ = idx;
        if (viewport_) {
            viewport_->EnsureItemVisible(idx, false);
        }
        NotifySelectionChanged();
        const size_t new_sel_count = selected_id_hashes_.size();
        const bool sole_border_changed =
            IsEffectiveDetailsView() &&
            ((prev_sel_count == 1 && new_sel_count > 1) ||
             (prev_sel_count > 1 && new_sel_count == 1));
        const bool scroll_changed =
            viewport_ && std::abs(viewport_->GetScrollOffsetY() - prev_scroll_y) > 0.01f;
        if (scroll_changed || sole_border_changed) {
            Invalidate();
        } else {
            InvalidateViewportItemPair(prev_focused, idx);
            InvalidateHeaderCheckboxIfStateChanged(
                prev_sel_count, new_sel_count, count);
        }
        event.handled = true;
        return;
    }

    // Details mode horizontal scroll with Left/Right when columns overflow horizontally
    if (!alt && !ctrl && !shift && IsEffectiveDetailsView() &&
        (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) &&
        h_scrollbar_ && h_scrollbar_->IsVisible()) {
        const float max_h = h_scrollbar_->GetMaxScrollOffset();
        if (max_h > 0.5f) {
            const float delta = (event.virtual_key == VK_RIGHT) ? 48.0f : -48.0f;
            horizontal_scroll_dip_ = std::clamp(horizontal_scroll_dip_ + delta, 0.0f, max_h);
            h_smooth_scroll_.Cancel(GetHost(), horizontal_scroll_dip_);
            h_scrollbar_->SetScrollOffset(horizontal_scroll_dip_);
            Invalidate();
            event.handled = true;
            return;
        }
    }

    // Arrow key navigation within list/grid (supports 2D Left/Right/Up/Down in Icon Grid & Storage Tile views!)
    const bool is_grid = !IsEffectiveDetailsView();
    if (!alt && snapshot_ && snapshot_->GetVisibleCount() > 0 &&
        (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
         (is_grid && (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT)) ||
         event.virtual_key == VK_HOME || event.virtual_key == VK_END ||
         event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT)) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        const size_t count = snapshot_->GetVisibleCount();
        const auto prev_focused = focused_display_index_;
        const size_t prev_sel_count = selected_id_hashes_.size();
        const float prev_scroll_y = viewport_ ? viewport_->GetScrollOffsetY() : 0.0f;
        const bool had_focus_item = focused_display_index_.has_value() && *focused_display_index_ < count;
        const bool prev_sole_was_focused =
            (prev_sel_count == 1 && had_focus_item &&
             selected_id_hashes_.contains(snapshot_->GetSortedEntry(*focused_display_index_).id_hash));
        size_t cur = had_focus_item ? *focused_display_index_ : 0;
        size_t next = cur;

        size_t row_step = 1;
        if (is_grid && viewport_) {
            const ui::GridParams gp = GetActiveGridParams();
            const float avail_w =
                (std::max)(gp.cell_width_dip, viewport_->GetViewportContentLocalRect().Width() - 8.0f);
            const float stride = (std::max)(1.0f, gp.cell_width_dip + gp.column_gap_dip);
            const int32_t cols = (std::max)(
                1,
                static_cast<int32_t>(std::floor((avail_w + gp.column_gap_dip) / stride)));
            row_step = static_cast<size_t>(cols);
        }

        if (!had_focus_item) {
            next = (event.virtual_key == VK_END) ? (count - 1) : 0;
        } else if (event.virtual_key == VK_LEFT) {
            next = (cur > 0) ? (cur - 1) : 0;
        } else if (event.virtual_key == VK_RIGHT) {
            next = (cur + 1 < count) ? (cur + 1) : (count - 1);
        } else if (event.virtual_key == VK_UP) {
            next = (cur >= row_step) ? (cur - row_step) : 0;
        } else if (event.virtual_key == VK_DOWN) {
            next = (cur + row_step < count) ? (cur + row_step) : (count - 1);
        } else if (event.virtual_key == VK_HOME) {
            next = 0;
        } else if (event.virtual_key == VK_END) {
            next = count - 1;
        } else if (event.virtual_key == VK_PRIOR) {
            const size_t page_step = row_step * 10;
            next = (cur > page_step) ? (cur - page_step) : 0;
        } else if (event.virtual_key == VK_NEXT) {
            const size_t page_step = row_step * 10;
            next = (std::min)(count - 1, cur + page_step);
        }

        bool can_narrow_invalidate = false;
        focused_display_index_ = next;
        if (ctrl && !shift) {
            // Ctrl+Arrow moves focus cursor without altering existing selections (for Space multi-toggle)
            shift_range_active_ = false;
            can_narrow_invalidate = true;
        } else if (!shift) {
            const DirectoryEntry& next_entry = snapshot_->GetSortedEntry(next);
            const bool was_sole_next =
                (prev_sel_count == 1 && selected_id_hashes_.contains(next_entry.id_hash));
            can_narrow_invalidate = (prev_sel_count == 0) || prev_sole_was_focused || was_sole_next;
            selection_anchor_index_ = next;
            selected_id_hashes_.clear();
            selected_id_hashes_.insert(next_entry.id_hash);
            cached_selected_files_bytes_ = next_entry.is_directory ? 0ULL : next_entry.file_size;
            selection_summary_cache_valid_ = true;
            shift_range_active_ = false;
        } else {
            const size_t anchor = selection_anchor_index_.value_or(0);
            const size_t lo = (std::min)(anchor, next);
            const size_t hi = (std::max)(anchor, next);
            if (!ctrl && shift_range_active_ && shift_range_anchor_ == anchor && selection_summary_cache_valid_) {
                // Incremental O(Delta) range expansion/contraction avoids O(N^2) when holding Shift+Down/PgDn!
                auto add_range = [&](size_t a, size_t b) {
                    for (size_t i = a; i <= b; ++i) {
                        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
                        if (selected_id_hashes_.insert(e.id_hash).second && !e.is_directory) {
                            cached_selected_files_bytes_ += e.file_size;
                        }
                    }
                };
                auto remove_range = [&](size_t a, size_t b) {
                    for (size_t i = a; i <= b; ++i) {
                        const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
                        if (selected_id_hashes_.erase(e.id_hash) > 0 && !e.is_directory) {
                            cached_selected_files_bytes_ = (cached_selected_files_bytes_ >= e.file_size)
                                ? (cached_selected_files_bytes_ - e.file_size)
                                : 0;
                        }
                    }
                };
                if (lo < shift_range_lo_) {
                    add_range(lo, (std::min)(hi, shift_range_lo_ - 1u));
                } else if (lo > shift_range_lo_) {
                    remove_range(shift_range_lo_, (std::min)(shift_range_hi_, lo - 1u));
                }
                if (hi > shift_range_hi_) {
                    add_range((std::max)(lo, shift_range_hi_ + 1u), hi);
                } else if (hi < shift_range_hi_) {
                    remove_range((std::max)(shift_range_lo_, hi + 1u), shift_range_hi_);
                }
                shift_range_lo_ = lo;
                shift_range_hi_ = hi;
            } else {
                if (!ctrl) {
                    selected_id_hashes_.clear();
                    selected_id_hashes_.reserve(hi - lo + 1u);
                    cached_selected_files_bytes_ = 0;
                    selection_summary_cache_valid_ = true;
                } else if (!selection_summary_cache_valid_) {
                    (void)ComputeSelectionSummary();
                }
                for (size_t i = lo; i <= hi; ++i) {
                    const DirectoryEntry& e = snapshot_->GetSortedEntry(i);
                    if (selected_id_hashes_.insert(e.id_hash).second && !e.is_directory) {
                        cached_selected_files_bytes_ += e.file_size;
                    }
                }
                shift_range_active_ = !ctrl;
                shift_range_anchor_ = anchor;
                shift_range_lo_ = lo;
                shift_range_hi_ = hi;
            }
        }

        if (viewport_) {
            viewport_->EnsureItemVisible(next, false);
        }
        NotifySelectionChanged();
        const bool scroll_changed =
            viewport_ && std::abs(viewport_->GetScrollOffsetY() - prev_scroll_y) > 0.01f;
        if (can_narrow_invalidate && !scroll_changed) {
            InvalidateViewportItemPair(prev_focused, next);
            InvalidateHeaderCheckboxIfStateChanged(
                prev_sel_count, selected_id_hashes_.size(), count);
        } else {
            Invalidate();
        }
        event.handled = true;
    }
}

void FileListViewport::OnChar(ui::CharEvent& event) {
    if (rename_controller_.IsRenaming() || !snapshot_ || snapshot_->GetVisibleCount() == 0) {
        return;
    }
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        return;
    }
    const wchar_t ch = event.ch;
    if (ch < 0x20 || (ch == L' ' && type_ahead_buf_.empty())) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms - type_ahead_last_tick_ms_ > 700ULL) {
        type_ahead_buf_.clear();
    }
    type_ahead_last_tick_ms_ = now_ms;

    const wchar_t low_ch = static_cast<wchar_t>(::towlower(ch));
    const bool single_repeat = (type_ahead_buf_.size() == 1 && type_ahead_buf_[0] == low_ch);
    if (!single_repeat) {
        type_ahead_buf_.push_back(low_ch);
    }

    const size_t count = snapshot_->GetVisibleCount();
    const size_t cur = (focused_display_index_.has_value() && *focused_display_index_ < count)
        ? *focused_display_index_
        : 0;
    const size_t start = single_repeat ? ((cur + 1) % count) : cur;

    auto matches = [](std::wstring_view name, const std::wstring& prefix) -> bool {
        if (name.size() < prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (static_cast<wchar_t>(::towlower(name[i])) != prefix[i]) {
                return false;
            }
        }
        return true;
    };

    for (size_t offset = 0; offset < count; ++offset) {
        const size_t idx = (start + offset) % count;
        const DirectoryEntry& entry = snapshot_->GetSortedEntry(idx);
        if (matches(entry.display_name, type_ahead_buf_)) {
            if (auto* h = GetHost()) {
                h->SetFocusFromKeyboard(true);
            }
            focused_display_index_ = idx;
            selection_anchor_index_ = idx;
            selected_id_hashes_.clear();
            selected_id_hashes_.insert(entry.id_hash);
            cached_selected_files_bytes_ = entry.is_directory ? 0ULL : entry.file_size;
            selection_summary_cache_valid_ = true;
            shift_range_active_ = false;
            if (viewport_) {
                viewport_->EnsureItemVisible(idx, false);
            }
            NotifySelectionChanged();
            Invalidate();
            event.handled = true;
            return;
        }
    }
}

// ============================================================================
// Inbound OLE Drag-and-Drop Hit-Testing & Edge Auto-Scroll
// ============================================================================

shell_view::DropTargetHitResult FileListViewport::HitTestOleDropTarget(
    PointF window_pos_dip,
    std::span<const std::wstring> dragged_files) {
    shell_view::DropTargetHitResult res{};
    if (!snapshot_ || !viewport_) {
        return res;
    }
    const bool is_virtual_share_container =
        shell_view::IsLinuxWslRootPath(snapshot_->folder_path) ||
        shell_view::IsUncHostRootPath(snapshot_->folder_path);
    if (snapshot_->is_zip_archive_view ||
        snapshot_->is_portable_device_view ||
        (snapshot_->is_read_only_volume && !is_virtual_share_container)) {
        SetDropHighlightedIndex(std::nullopt);
        return res;
    }

    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (!GetLocalBounds().Contains(local_pt)) {
        StopOleDragEdgeAutoScroll();
        return res;
    }

    // Drive 32 DIP top/bottom edge linear auto-scroll during OLE drag over!
    viewport_->UpdateExternalDragPointer(local_pt);

    auto hit_idx = viewport_->HitTestItemAtViewportLocalPoint(local_pt);
    if (IsPointInDetailsRightBlankZone(local_pt)) {
        hit_idx.reset();
    }

    std::optional<size_t> next_highlight;
    if (hit_idx.has_value() && *hit_idx < snapshot_->GetVisibleCount()) {
        const DirectoryEntry& item = snapshot_->GetSortedEntry(*hit_idx);
        const uint64_t item_hash = item.id_hash;
        const std::wstring_view first_dragged = dragged_files.empty()
            ? std::wstring_view{}
            : std::wstring_view(dragged_files.front());
        if (!ole_drag_hashes_valid_ ||
            ole_drag_cached_count_ != dragged_files.size() ||
            ole_drag_cached_first_path_ != first_dragged) {
            ole_drag_source_hashes_.clear();
            ole_drag_source_hashes_.reserve(dragged_files.size());
            for (const auto& df : dragged_files) {
                ole_drag_source_hashes_.insert(
                    HashNormalizedPathFnv1a64(os::FileSystemUtils::StripExtendedLengthPrefix(df)));
            }
            ole_drag_hashes_valid_ = true;
            ole_drag_cached_count_ = dragged_files.size();
            ole_drag_cached_first_path_ = std::wstring(first_dragged);
        }
        const bool is_self_dragged = ole_drag_source_hashes_.contains(item_hash);

        if (!is_self_dragged) {
            if (item.is_virtual_node) {
                if (item.kind == shell_view::ShellItemKind::VirtualRecycleBin) {
                    next_highlight = hit_idx;
                    res.kind = shell_view::DropEntityKind::RecycleBinItem;
                    res.target_path = std::wstring(shell_view::kVirtualPathRecycleBin);
                    res.target_display_name = std::wstring(item.display_name);
                } else if (item.kind == shell_view::ShellItemKind::VirtualUserFolder &&
                           desktop_model_ != nullptr) {
                    next_highlight = hit_idx;
                    res.kind = shell_view::DropEntityKind::SubFolderItem;
                    res.target_path = desktop_model_->GetUserProfilePath().wstring();
                    res.target_display_name = std::wstring(item.display_name);
                }
                SetDropHighlightedIndex(next_highlight);
                return res;
            }

            if (item.is_directory) {
                next_highlight = hit_idx;
                res.kind = shell_view::DropEntityKind::SubFolderItem;
                res.target_path = std::wstring(item.full_path);
                res.target_display_name = std::wstring(item.display_name);
                SetDropHighlightedIndex(next_highlight);
                return res;
            }
            if (item.is_shortcut) {
                CachedShortcutDropTarget resolved{};
                if (const auto it = shortcut_drop_cache_.find(item.id_hash);
                    it != shortcut_drop_cache_.end()) {
                    resolved = it->second;
                } else {
                    shell_view::OleDragDropEngine::ClassifyShortcutDropTarget(
                        item.full_path,
                        resolved.kind,
                        resolved.resolved_target);
                    shortcut_drop_cache_.emplace(item.id_hash, resolved);
                }
                if (resolved.kind == shell_view::DropEntityKind::SubFolderItem ||
                    resolved.kind == shell_view::DropEntityKind::ExecutableOrShortcutItem) {
                    next_highlight = hit_idx;
                    res.kind = resolved.kind;
                    res.target_path = resolved.resolved_target.empty()
                        ? std::wstring(item.full_path)
                        : resolved.resolved_target;
                    res.target_display_name = std::wstring(item.display_name);
                    SetDropHighlightedIndex(next_highlight);
                    return res;
                }
                // Non-folder / non-exe shortcuts (.url or document .lnk) fall through to current folder
            } else if (item.is_executable) {
                next_highlight = hit_idx;
                res.kind = shell_view::DropEntityKind::ExecutableOrShortcutItem;
                res.target_path = std::wstring(item.full_path);
                res.target_display_name = std::wstring(item.display_name);
                SetDropHighlightedIndex(next_highlight);
                return res;
            }
        }
    }

    SetDropHighlightedIndex(std::nullopt);
    if (is_virtual_share_container) {
        return res;
    }

    res.kind = shell_view::DropEntityKind::FolderOrBlankBackground;
    if (snapshot_->folder_path == shell_view::kVirtualPathDesktop) {
        res.target_path = std::wstring(shell_view::kVirtualPathDesktop);
        res.target_display_name = TrZhEn(L"桌面", L"Desktop");
    } else {
        res.target_path = snapshot_->folder_path;
        res.target_display_name = TabBarController::ResolvePathDisplayTitle(snapshot_->folder_path);
    }
    return res;
}

void FileListViewport::StopOleDragEdgeAutoScroll() noexcept {
    if (viewport_) {
        viewport_->StopEdgeAutoScroll();
    }
    shortcut_drop_cache_.clear();
    ole_drag_hashes_valid_ = false;
    ole_drag_cached_count_ = 0;
    ole_drag_cached_first_path_.clear();
    ole_drag_source_hashes_.clear();
    SetDropHighlightedIndex(std::nullopt);
}

} // namespace liteshell::modules::file_manager
