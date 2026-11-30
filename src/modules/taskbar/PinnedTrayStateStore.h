#pragma once

#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/window/Win32Window.h"
#include "core/config/ConfigCenter.h"

namespace liteshell::modules::taskbar {

// ============================================================================
// PinnedTrayStateStore: Persistent Ordered System Tray Pinning State
// Persists pinned tray icon stable IDs (GUID or normalized exe_path + uID)
// in state/tray_state.toml so inline taskbar tray icons survive restarts.
// ============================================================================

class PinnedTrayStateStore {
public:
    PinnedTrayStateStore() = default;
    ~PinnedTrayStateStore() = default;

    PinnedTrayStateStore(const PinnedTrayStateStore&) = delete;
    PinnedTrayStateStore& operator=(const PinnedTrayStateStore&) = delete;

    // Initializes from ConfigCenter's state directory (or %APPDATA%\LiteShell\state\tray_state.toml).
    bool Initialize(core::ConfigCenter* config_center);

    // Initializes directly from an explicit state file path (ideal for isolated unit tests).
    bool InitializeAtPath(const std::filesystem::path& explicit_state_file);

    [[nodiscard]] const std::filesystem::path& GetStateFilePath() const noexcept {
        return state_file_path_;
    }

    // Computes canonical stable identifier for a tray icon:
    // 1. "guid:{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}" if NIF_GUID & non-zero GUID
    // 2. "exe:<lowercase_normalized_exe_path>#<uid>" if process image path is known
    // 3. Fallback "hwnd:<hwnd_hex>#<uid>"
    [[nodiscard]] static std::string ComputeStableId(const os::TrayIconEntry& entry);

    // Secondary exe_path+uid fallback ID when an entry also carries a GUID.
    [[nodiscard]] static std::string ComputeExeFallbackId(const os::TrayIconEntry& entry);

    [[nodiscard]] bool IsPinned(std::string_view stable_id) const noexcept;
    [[nodiscard]] bool IsEntryPinned(const os::TrayIconEntry& entry) const;
    [[nodiscard]] std::optional<size_t> GetPinnedIndex(std::string_view stable_id) const noexcept;
    [[nodiscard]] std::optional<size_t> GetEntryPinnedIndex(const os::TrayIconEntry& entry) const;

    // Pins stable_id at optional insert_index (or moves it there if already pinned).
    bool PinAt(
        std::string_view stable_id,
        std::optional<size_t> insert_index = std::nullopt,
        bool save_immediately = true);

    bool PinEntryAt(
        const os::TrayIconEntry& entry,
        std::optional<size_t> insert_index = std::nullopt,
        bool save_immediately = true);

    bool Unpin(std::string_view stable_id, bool save_immediately = true);
    bool UnpinEntry(const os::TrayIconEntry& entry, bool save_immediately = true);

    bool Reorder(size_t from_index, size_t to_index, bool save_immediately = true);

    [[nodiscard]] std::vector<std::string> GetOrderedPinnedIds() const;

    // Filters and orders active non-hidden tray entries that are pinned to the taskbar.
    [[nodiscard]] std::vector<os::TrayIconEntry> ResolveOrderedPinnedEntries(
        std::span<const os::TrayIconEntry> all_entries) const;

    bool LoadFromDisk();
    bool SaveNow() const;

private:
    [[nodiscard]] static std::string NormalizeStableId(std::string_view raw_id);
    [[nodiscard]] std::string SerializeToTomlLocked() const;
    bool ParseFromTomlTextLocked(std::string_view utf8_toml);

    std::filesystem::path state_file_path_;
    mutable std::shared_mutex mutex_;
    std::vector<std::string> pinned_ids_;
};

// ============================================================================
// TrayDragGhostWindow: Lightweight Per-Pixel Alpha Drag Ghost Follower
// Follows cursor seamlessly across TrayOverflowFlyout and TaskbarWindow during
// drag-to-pin / drag-to-unpin / reorder operations without stealing focus.
// ============================================================================

class TrayDragGhostWindow {
public:
    TrayDragGhostWindow() = default;
    ~TrayDragGhostWindow() noexcept { Shutdown(); }

    TrayDragGhostWindow(const TrayDragGhostWindow&) = delete;
    TrayDragGhostWindow& operator=(const TrayDragGhostWindow&) = delete;

    void ShowOrMove(
        const os::DecodedIconBitmap& icon_bmp,
        PointI cursor_screen_pt,
        uint32_t dpi,
        bool is_dark_mode = true) noexcept;

    void Hide() noexcept;
    void Shutdown() noexcept;
    [[nodiscard]] bool IsVisible() const noexcept { return visible_ && hwnd_ != nullptr; }

private:
    bool EnsureWindowCreated() noexcept;
    void RenderLayeredSurface(
        const os::DecodedIconBitmap& icon_bmp,
        PointI cursor_screen_pt,
        uint32_t dpi,
        bool is_dark_mode) noexcept;

    HWND hwnd_ = nullptr;
    bool visible_ = false;
    uint64_t cached_icon_hash_ = 0;
    uint32_t cached_dpi_ = 0;
    bool cached_dark_mode_ = true;
    int32_t box_size_px_ = 36;
};

} // namespace liteshell::modules::taskbar
