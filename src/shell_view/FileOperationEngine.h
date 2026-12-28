#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "shell_view/DesktopNamespaceModel.h"

namespace liteshell::shell_view {

// ============================================================================
// 3.1.4 & 3.5 FileOperationEngine: Shared Background STA IFileOperation Engine
// & Process-Wide Unified File + Desktop Layout Undo/Redo Stack (Ctrl+Z / Ctrl+Y)
// ============================================================================

enum class UndoTransactionKind : uint8_t {
    Copy = 0,
    Move,
    Rename,
    DeleteToRecycleBin,
    NewItem,
    DesktopLayoutMove,
    CreateShortcut,
    UnlinkReparsePoint,
};

struct DesktopGridCoordDelta {
    uint64_t item_id_hash = 0;
    std::wstring item_path;
    int32_t old_col = 0;
    int32_t old_row = 0;
    int32_t new_col = 0;
    int32_t new_row = 0;
};

struct ReparseLinkSnapshot {
    uint32_t reparse_tag = 0;                // IO_REPARSE_TAG_SYMLINK or IO_REPARSE_TAG_MOUNT_POINT
    uint32_t original_attributes = 0;        // FILE_ATTRIBUTE_* on the reparse node itself
    uint32_t symlink_flags = 0;              // SYMLINK_FLAG_RELATIVE for relative symlinks
    bool is_directory = false;
    bool is_volume_mount_point = false;      // True when target is \\?\Volume{GUID}\ mount point
    std::wstring target_print_or_subst;      // Win32 target path or Volume GUID path
    std::vector<uint8_t> raw_reparse_buffer; // Exact FSCTL_GET_REPARSE_POINT bytes for bit-exact restore
};

struct FileOpPairRecord {
    std::wstring source_path;
    std::wstring result_path;
    std::optional<std::pair<int32_t, int32_t>> saved_desktop_grid_pos;
    bool is_directory = false;
    std::optional<ReparseLinkSnapshot> reparse_snapshot;
    std::wstring recycled_path;
    std::wstring shell_new_template_path;
    uint64_t initial_write_time_100ns = 0;
    uint64_t initial_file_size = 0;
};

struct UndoTransaction {
    UndoTransactionKind kind = UndoTransactionKind::Move;
    std::vector<FileOpPairRecord> file_records;
    std::vector<DesktopGridCoordDelta> layout_deltas;
    uint64_t timestamp_ms = 0;
    uint64_t created_filetime_100ns = 0;
};

struct FileOperationOutcome {
    bool succeeded = false;
    bool any_aborted = false;
    HRESULT hr = S_OK;
    std::vector<std::wstring> created_or_affected_paths;
    std::vector<std::pair<std::wstring, std::wstring>> renamed_pairs;
};

struct PinnedShortcutSpec {
    std::wstring display_name;
    std::wstring target_path; // Filesystem path, shell:... virtual path, shell:AppsFolder\<AUMID>, or URI
    std::wstring arguments;
    std::wstring working_dir;
    bool run_as_admin = false;
    bool is_uri = false;
};

class FileOperationEngine {
public:
    using OperationCallback = std::function<void(const Result<FileOperationOutcome>&)>;
    using DesktopLayoutRestoreCallback =
        std::function<void(const std::vector<DesktopGridCoordDelta>& deltas, bool is_undo)>;

    // Strictly single-step undo/redo: only the immediate last action can be rolled back.
    inline static constexpr size_t kMaxUndoStackDepth = 1;

    FileOperationEngine();
    ~FileOperationEngine();

    FileOperationEngine(const FileOperationEngine&) = delete;
    FileOperationEngine& operator=(const FileOperationEngine&) = delete;

    bool Initialize(
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus,
        DesktopNamespaceModel* desktop_model = nullptr);

    void Shutdown() noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    // Registers the Desktop module's grid coordinate restore handler for unified Ctrl+Z / Ctrl+Y.
    void SetDesktopLayoutRestoreCallback(DesktopLayoutRestoreCallback callback);

    // ------------------------------------------------------------------------
    // Asynchronous STA IFileOperation Primitives (Supports UAC & Progress UI)
    // ------------------------------------------------------------------------

    // Copies source_paths into destination_folder.
    // Automatically detects same-directory in-place paste (Ctrl+C -> Ctrl+V) and attaches
    // FOF_RENAMEONCOLLISION to silently generate "- 副本" / "- Copy".
    void CopyItemsAsync(
        std::vector<std::wstring> source_paths,
        std::wstring destination_folder,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true);

    // Moves source_paths into destination_folder.
    void MoveItemsAsync(
        std::vector<std::wstring> source_paths,
        std::wstring destination_folder,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true,
        std::vector<std::optional<std::pair<int32_t, int32_t>>> saved_desktop_coords = {});

    // Renames a single file or directory in-place to new_file_name.
    void RenameItemAsync(
        std::wstring item_path,
        std::wstring new_file_name,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true);

    // Batch-renames multiple selected items with sequential numbering (focused item first,
    // preserving each file's own extension unless the focused item's extension was changed,
    // skipping existing disk collisions, recorded as a single Ctrl+Z undo transaction).
    void RenameItemsBatchAsync(
        std::vector<std::wstring> item_paths,
        std::wstring primary_old_raw_name,
        bool primary_is_directory,
        std::wstring new_raw_name,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true);

    // Read-only non-locking inspection of IO_REPARSE_TAG_SYMLINK / IO_REPARSE_TAG_MOUNT_POINT
    // via FILE_FLAG_OPEN_REPARSE_POINT + FSCTL_GET_REPARSE_POINT (never hydrates cloud files).
    [[nodiscard]] static bool TryInspectReparseLink(
        std::wstring_view path,
        ReparseLinkSnapshot& out_snapshot);

    // Deletes items to the Recycle Bin (permanent == false) or permanently (Shift+Delete, permanent == true).
    void DeleteItemsAsync(
        std::vector<std::wstring> item_paths,
        bool permanent = false,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true,
        std::vector<std::optional<std::pair<int32_t, int32_t>>> saved_desktop_coords = {},
        bool capture_affected_paths = false);

    // Creates a new folder (Ctrl+Shift+N) or file inside parent_folder, auto-resolving name collisions.
    void CreateNewItemAsync(
        std::wstring parent_folder,
        std::wstring desired_name,
        bool is_directory = true,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true);

    // Creates .lnk shortcuts in destination_folder pointing to target_paths (supports Alt+Drop / Paste Shortcut).
    void CreateShortcutsAsync(
        std::vector<std::wstring> target_paths,
        std::wstring destination_folder,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true);

    // Creates a .lnk (or .url for URI) shortcut from a Start Menu pinned item, preserving display name,
    // arguments, working directory, and elevation flag.
    void CreatePinnedShortcutAsync(
        PinnedShortcutSpec spec,
        std::wstring destination_folder,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true);

    // Empties the system Recycle Bin on the STA thread and broadcasts RecycleBinStateChangedEvent.
    void EmptyRecycleBinAsync(
        HWND owner_hwnd = nullptr,
        bool show_confirmation = true,
        OperationCallback on_complete = nullptr);

    // Restores all items currently in the system Recycle Bin on the STA thread.
    void RestoreAllRecycleBinItemsAsync(
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr);

    // Creates a .lnk shortcut to a virtual/known Shell folder (e.g. Recycle Bin, This PC) via PIDL on STA.
    void CreateKnownFolderShortcutAsync(
        const KNOWNFOLDERID& known_folder_id,
        std::wstring destination_folder,
        std::wstring base_display_name,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr,
        bool record_undo = true);

    // Opens the native Windows Properties dialog (Alt+Enter / Alt+DoubleClick) on the STA thread.
    void ShowNativePropertiesDialogAsync(
        std::vector<std::wstring> item_paths,
        HWND owner_hwnd = nullptr);

    // ------------------------------------------------------------------------
    // Clipboard File Copy / Cut / Paste Integration (CF_HDROP + Preferred DropEffect)
    // ------------------------------------------------------------------------

    // Writes file paths to the system clipboard with DROPEFFECT_COPY (is_cut == false)
    // or DROPEFFECT_MOVE (is_cut == true), tracking cut-ghost paths for 50% translucent rendering.
    bool WriteFilesToClipboard(
        std::span<const std::wstring> file_paths,
        bool is_cut,
        HWND owner_hwnd = nullptr);

    // Checks if a specific path (or its precomputed normalized path hash) is in the pending Ctrl+X cut-ghost set.
    [[nodiscard]] bool IsPathInCutGhostState(std::wstring_view file_path) const;
    [[nodiscard]] bool IsPathHashInCutGhostState(uint64_t normalized_path_hash) const noexcept;
    void ClearCutGhostState();

    // Checks if the system clipboard currently contains CF_HDROP files ready to paste.
    [[nodiscard]] static bool CanPasteFilesFromClipboard() noexcept;

    // Reads CF_HDROP and Preferred DropEffect from the clipboard and executes CopyItemsAsync or MoveItemsAsync.
    bool PasteFilesFromClipboardAsync(
        std::wstring destination_folder,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr);

    // Reads CF_HDROP from the clipboard and creates .lnk shortcuts in destination_folder ("Paste shortcut").
    bool PasteShortcutsFromClipboardAsync(
        std::wstring destination_folder,
        HWND owner_hwnd = nullptr,
        OperationCallback on_complete = nullptr);

    // Copies full double-quoted file paths to clipboard as text (Ctrl+Shift+C).
    static bool CopyQuotedPathsToClipboard(
        std::span<const std::wstring> file_paths,
        HWND owner_hwnd = nullptr);

    // ------------------------------------------------------------------------
    // Process-Wide Global Unified Undo / Redo Stack (Ctrl+Z / Ctrl+Y)
    // ------------------------------------------------------------------------

    void PushUndoTransaction(UndoTransaction transaction);
    void PushDesktopLayoutUndo(std::vector<DesktopGridCoordDelta> deltas);

    [[nodiscard]] bool CanUndo() const noexcept;
    [[nodiscard]] bool CanRedo() const noexcept;
    [[nodiscard]] std::optional<UndoTransactionKind> PeekUndoKind() const noexcept;
    [[nodiscard]] std::optional<UndoTransactionKind> PeekRedoKind() const noexcept;

    void UndoLastAsync(HWND owner_hwnd = nullptr, OperationCallback on_complete = nullptr);
    void RedoLastAsync(HWND owner_hwnd = nullptr, OperationCallback on_complete = nullptr);

    void ClearUndoHistory() noexcept;

private:
    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    void SubmitToStaAndNotifyMain(
        std::function<Result<FileOperationOutcome>()> sta_work,
        OperationCallback on_complete);

    [[nodiscard]] static Result<FileOperationOutcome> ExecuteRestoreFromRecycleBinOnSta(
        const std::vector<FileOpPairRecord>& records,
        HWND owner_hwnd);

    core::ThreadPool* thread_pool_{nullptr};
    core::EventBus* event_bus_{nullptr};
    DesktopNamespaceModel* desktop_model_{nullptr};

    std::shared_ptr<AsyncLifetime> async_lifetime_;
    std::atomic<bool> initialized_{false};

    mutable std::mutex undo_mutex_;
    std::vector<UndoTransaction> undo_stack_;
    std::vector<UndoTransaction> redo_stack_;
    DesktopLayoutRestoreCallback layout_restore_callback_;
    std::atomic<bool> undo_redo_in_flight_{false};

    std::atomic<bool> has_cut_ghosts_{false};
    mutable std::shared_mutex cut_ghost_mutex_;
    std::unordered_set<uint64_t> cut_ghost_hashes_;
};

} // namespace liteshell::shell_view

namespace liteshell {
using shell_view::DesktopGridCoordDelta;
using shell_view::FileOperationEngine;
using shell_view::FileOperationOutcome;
using shell_view::FileOpPairRecord;
using shell_view::ReparseLinkSnapshot;
using shell_view::UndoTransaction;
using shell_view::UndoTransactionKind;
} // namespace liteshell
