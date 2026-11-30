#pragma once

#include "os/pch.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/PinnedItemsManager.h"

namespace liteshell::shell_view {

// ============================================================================
// 3.1.4 & 3.5 OleDragDropEngine: Cross-Process IDropTarget / IDataObject /
// IDropSource Engine with Entity Delivery & 400ms Hover-Open Activation
// ============================================================================

inline constexpr uint32_t kDragHoverOpenDelayMs = 360;

enum class DropEntityKind : uint8_t {
    None = 0,
    FolderOrBlankBackground,  // Drop onto folder background or Desktop blank grid
    SubFolderItem,            // Drop onto a folder icon -> move/copy into that folder
    ExecutableOrShortcutItem, // Drop onto .exe / app .lnk -> launch exe with dropped paths as args
    RecycleBinItem,           // Drop onto Recycle Bin icon -> move to Recycle Bin
    PinTargetArea,            // Drop onto Start Menu / Taskbar / Quick Access -> pin item
    InternalReorderOnly,      // Internal grid/list reordering handled by the host view
};

struct DropTargetHitResult {
    DropEntityKind kind = DropEntityKind::None;
    std::wstring target_path;         // Destination folder path, .exe path, or Recycle Bin virtual path
    std::wstring target_display_name; // Optional UI label for DROPDESCRIPTION (derived from target_path if empty)
    events::PinTargetArea pin_area = events::PinTargetArea::None;
    std::optional<size_t> pin_insert_index;

    // True when dragging existing desktop items over Desktop blank background (in-place grid rearrange
    // when no Ctrl/Alt copy/link modifier is held, suppressing redundant "Move to Desktop" text).
    bool is_desktop_in_place_rearrange = false;

    // Optional hover-dwell identifier (e.g. collapsed sidebar tree node).
    // If non-zero and hovered continuously for >= kDragHoverOpenDelayMs during drag, triggers on_hover_dwell.
    uint64_t hover_dwell_id = 0;
};

struct WindowDropTargetCallbacks {
    // Hit-tests the current screen point during DragEnter / DragOver / Drop.
    std::function<DropTargetHitResult(PointI screen_pt, std::span<const std::wstring> dragged_files)>
        on_hit_test;

    // Visual feedback notifications for host view (ghost preview, cell highlight, marquee).
    std::function<void(PointI screen_pt, std::span<const std::wstring> dragged_files, const DropTargetHitResult& hit)>
        on_drag_enter;
    std::function<void(PointI screen_pt, std::span<const std::wstring> dragged_files, const DropTargetHitResult& hit)>
        on_drag_over;
    std::function<void()> on_drag_leave;

    // Invoked when the user hovers over a non-zero hover_dwell_id for >= 400ms
    // (e.g. Start Button -> Open Start Menu; File Manager Tab -> Switch Active Tab).
    std::function<void(uint64_t hover_dwell_id, PointI screen_pt)> on_hover_dwell;

    // Optional custom drop override (return true if the host handled the drop itself, e.g. Desktop icon grid move).
    std::function<bool(
        PointI screen_pt,
        std::span<const std::wstring> dropped_files,
        const DropTargetHitResult& hit,
        DWORD key_state,
        DWORD* inout_effect)>
        on_custom_drop;
};

class OleDragDropEngine {
public:
    OleDragDropEngine();
    ~OleDragDropEngine();

    OleDragDropEngine(const OleDragDropEngine&) = delete;
    OleDragDropEngine& operator=(const OleDragDropEngine&) = delete;

    bool Initialize(
        FileOperationEngine* file_op_engine,
        PinnedItemsManager* pinned_manager = nullptr,
        core::EventBus* event_bus = nullptr);

    void Shutdown() noexcept;

    // ------------------------------------------------------------------------
    // Outbound OLE Drag-and-Drop (IDataObject + IDropSource -> DoDragDrop)
    // ------------------------------------------------------------------------

    // Starts a synchronous OLE drag-and-drop loop for one or more file/folder paths.
    // Returns the performed DROPEFFECT (DROPEFFECT_COPY, DROPEFFECT_MOVE, DROPEFFECT_LINK, or DROPEFFECT_NONE).
    static DWORD PerformFileDragDrop(
        std::span<const std::wstring> file_paths,
        DWORD allowed_effects = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

    // Starts a Win11-style link-only outbound OLE drag-and-drop for a Start Menu pinned item.
    // Provides CF_HDROP, CFSTR_SHELLIDLIST (for Explorer compatibility on virtual/UWP targets),
    // full pinned shortcut metadata, and a translucent drag image with DROPDESCRIPTION tooltip.
    static DWORD PerformPinnedItemDragDrop(
        const core::PinnedAppItem& item,
        const std::filesystem::path& cached_icon_path = {});

    // ------------------------------------------------------------------------
    // Inbound Window IDropTarget Registration & Entity Delivery
    // ------------------------------------------------------------------------

    bool RegisterWindowDropTarget(HWND hwnd, WindowDropTargetCallbacks callbacks);
    void RevokeWindowDropTarget(HWND hwnd) noexcept;

    // Cross-IL Medium-IL Drop Bridge dispatchers (called on Host main UI thread).
    static DWORD DispatchBridgedDragHover(
        HWND target_hwnd,
        PointI screen_pt,
        DWORD key_state,
        DWORD allowed_effects,
        const std::vector<std::wstring>& paths,
        bool has_virtual_or_deferred,
        bool is_enter);
    static void DispatchBridgedDragLeave(HWND target_hwnd);
    static DWORD DispatchBridgedDrop(
        HWND target_hwnd,
        PointI screen_pt,
        DWORD key_state,
        DWORD allowed_effects,
        const std::vector<std::wstring>& paths,
        bool is_staged_temp,
        const std::wstring& stage_root);

    // Executes the standard entity drop delivery (SubFolder move/copy, Executable launch with args,
    // RecycleBin delete, or PinArea pin) when on_custom_drop does not intercept it.
    bool ExecuteEntityDropDelivery(
        HWND owner_hwnd,
        std::span<const std::wstring> dropped_files,
        const DropTargetHitResult& hit,
        DWORD key_state,
        DWORD* out_effect,
        DWORD allowed_effects = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

    bool ExecutePinnedShortcutDropDelivery(
        HWND owner_hwnd,
        PinnedShortcutSpec spec,
        const DropTargetHitResult& hit,
        DWORD* out_effect);

    // ------------------------------------------------------------------------
    // Static Utilities
    // ------------------------------------------------------------------------

    // Extracts CF_HDROP (or CFSTR_SHELLIDLIST fallback) file paths from an OLE IDataObject.
    [[nodiscard]] static std::vector<std::wstring> ExtractDropFilePaths(IDataObject* data_object);

    // Probes whether IDataObject advertises any supported file drop format
    // (CF_HDROP, CFSTR_FILEDESCRIPTORW/A + CFSTR_FILECONTENTS, or CFSTR_SHELLIDLIST).
    [[nodiscard]] static bool HasSupportedFileDropFormat(IDataObject* data_object) noexcept;

    // Materializes virtual file descriptors (CFSTR_FILEDESCRIPTORW/A + CFSTR_FILECONTENTS)
    // into a fresh temp staging folder and returns the staged top-level paths.
    [[nodiscard]] static std::vector<std::wstring> MaterializeVirtualFilesToTempStage(
        IDataObject* data_object,
        std::wstring* out_stage_root = nullptr);

    // Computes standard Windows 11 Shell drop effect across one or more source paths
    // (Move when all items share the destination's underlying volume, Copy across volumes/mount-points,
    // Ctrl = Copy, Shift = Move, Alt or Ctrl+Shift = Link).
    [[nodiscard]] static DWORD ComputeMultiFileDropEffect(
        std::span<const std::wstring> source_paths,
        std::wstring_view destination_folder,
        DWORD grf_key_state,
        DWORD allowed_effects,
        bool allow_same_folder_move = false) noexcept;

    [[nodiscard]] static DWORD ComputeStandardFileDropEffect(
        std::wstring_view first_source_path,
        std::wstring_view destination_folder,
        DWORD grf_key_state,
        DWORD allowed_effects) noexcept;

    // Classifies a .lnk / .url shortcut path as a folder drop target, executable launch target, or None.
    static void ClassifyShortcutDropTarget(
        std::wstring_view shortcut_path,
        DropEntityKind& out_kind,
        std::wstring& out_resolved_target) noexcept;

    // Returns true iff paths is non-empty and every item is a folder (or folder .lnk shortcut)
    // eligible to be pinned to Quick Access.
    [[nodiscard]] static bool CanPinItemsToQuickAccess(
        std::span<const std::wstring> paths) noexcept;

private:
    FileOperationEngine* file_op_engine_{nullptr};
    PinnedItemsManager* pinned_manager_{nullptr};
    core::EventBus* event_bus_{nullptr};

    std::mutex registered_mutex_;
    std::unordered_set<HWND> registered_hwnds_;
};

} // namespace liteshell::shell_view

namespace liteshell {
using shell_view::DropEntityKind;
using shell_view::DropTargetHitResult;
using shell_view::kDragHoverOpenDelayMs;
using shell_view::OleDragDropEngine;
using shell_view::WindowDropTargetCallbacks;
} // namespace liteshell
