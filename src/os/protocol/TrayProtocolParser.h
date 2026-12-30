#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.2.5 System Tray Protocol (Shell_NotifyIcon dwData=1 & GetRect dwData=3)
// ============================================================================

struct ScopedIconHandle {
    HICON handle = nullptr;

    ScopedIconHandle() noexcept = default;
    explicit ScopedIconHandle(HICON h) noexcept : handle(h) {}
    ~ScopedIconHandle() noexcept { Reset(); }

    ScopedIconHandle(const ScopedIconHandle&) = delete;
    ScopedIconHandle& operator=(const ScopedIconHandle&) = delete;

    ScopedIconHandle(ScopedIconHandle&& other) noexcept : handle(other.Release()) {}
    ScopedIconHandle& operator=(ScopedIconHandle&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    void Reset(HICON new_handle = nullptr) noexcept {
        if (handle != nullptr && handle != new_handle) {
            ::DestroyIcon(handle);
        }
        handle = new_handle;
    }

    [[nodiscard]] HICON Release() noexcept {
        HICON tmp = handle;
        handle = nullptr;
        return tmp;
    }

    [[nodiscard]] HICON Get() const noexcept { return handle; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle != nullptr; }
};

struct SharedPixelBuffer {
    SharedPixelBuffer() noexcept = default;

    SharedPixelBuffer(std::vector<uint8_t>&& vec)
        : storage_(vec.empty() ? nullptr
                               : std::make_shared<const std::vector<uint8_t>>(std::move(vec))) {}

    SharedPixelBuffer(const std::vector<uint8_t>& vec)
        : storage_(vec.empty() ? nullptr
                               : std::make_shared<const std::vector<uint8_t>>(vec)) {}

    explicit SharedPixelBuffer(std::shared_ptr<const std::vector<uint8_t>> ptr) noexcept
        : storage_(std::move(ptr)) {}

    SharedPixelBuffer& operator=(std::vector<uint8_t>&& vec) {
        storage_ = vec.empty() ? nullptr
                               : std::make_shared<const std::vector<uint8_t>>(std::move(vec));
        return *this;
    }

    SharedPixelBuffer& operator=(const std::vector<uint8_t>& vec) {
        storage_ = vec.empty() ? nullptr
                               : std::make_shared<const std::vector<uint8_t>>(vec);
        return *this;
    }

    SharedPixelBuffer& operator=(std::shared_ptr<const std::vector<uint8_t>> ptr) noexcept {
        storage_ = std::move(ptr);
        return *this;
    }

    [[nodiscard]] bool empty() const noexcept {
        return !storage_ || storage_->empty();
    }

    [[nodiscard]] size_t size() const noexcept {
        return storage_ ? storage_->size() : 0u;
    }

    [[nodiscard]] const uint8_t* data() const noexcept {
        return (storage_ && !storage_->empty()) ? storage_->data() : nullptr;
    }

    [[nodiscard]] const uint8_t& operator[](size_t index) const noexcept {
        return (*storage_)[index];
    }

    [[nodiscard]] auto begin() const noexcept {
        static const std::vector<uint8_t> kEmpty;
        return storage_ ? storage_->begin() : kEmpty.begin();
    }

    [[nodiscard]] auto end() const noexcept {
        static const std::vector<uint8_t> kEmpty;
        return storage_ ? storage_->end() : kEmpty.end();
    }

    void clear() noexcept {
        storage_.reset();
    }

    [[nodiscard]] const std::shared_ptr<const std::vector<uint8_t>>& SharedPtr() const noexcept {
        return storage_;
    }

    [[nodiscard]] long UseCount() const noexcept {
        return storage_.use_count();
    }

    operator const std::vector<uint8_t>&() const noexcept {
        static const std::vector<uint8_t> kEmpty;
        return storage_ ? *storage_ : kEmpty;
    }

private:
    std::shared_ptr<const std::vector<uint8_t>> storage_;
};

struct DecodedIconBitmap {
    int32_t width = 0;
    int32_t height = 0;
    SharedPixelBuffer premultiplied_bgra; // 4 bytes per pixel (B, G, R, A), CoW/shared zero-copy
    uint64_t pixel_hash = 0;

    [[nodiscard]] bool IsValid() const noexcept {
        return width > 0 && height > 0 &&
               premultiplied_bgra.size() ==
                   static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    }
};

// Dual-key index: GUID (when NIF_GUID & non-zero) priority -> fallback (hWnd, uID)
struct TrayItemKey {
    bool use_guid = false;
    GUID guid{};
    HWND hwnd = nullptr;
    uint32_t uid = 0;

    [[nodiscard]] static bool IsNonZeroGuid(const GUID& g) noexcept {
        constexpr GUID kZeroGuid{};
        return std::memcmp(&g, &kZeroGuid, sizeof(GUID)) != 0;
    }

    [[nodiscard]] static TrayItemKey FromFields(
        uint32_t flags, const GUID& item_guid, HWND owner_hwnd, uint32_t item_uid) noexcept {
        TrayItemKey key{};
        key.hwnd = owner_hwnd;
        key.uid = item_uid;
        if ((flags & NIF_GUID) != 0 && IsNonZeroGuid(item_guid)) {
            key.use_guid = true;
            key.guid = item_guid;
        }
        return key;
    }

    [[nodiscard]] bool Matches(const TrayItemKey& other) const noexcept {
        if (use_guid != other.use_guid) {
            return false;
        }
        if (use_guid) {
            return std::memcmp(&guid, &other.guid, sizeof(GUID)) == 0;
        }
        return hwnd == other.hwnd && uid == other.uid;
    }

    [[nodiscard]] bool MatchesHwndUid(const TrayItemKey& other) const noexcept {
        return hwnd != nullptr && hwnd == other.hwnd && uid == other.uid;
    }
};

struct TrayIconEntry {
    TrayItemKey key;
    HWND hwnd = nullptr;
    uint32_t uid = 0;
    uint32_t callback_message = 0;
    uint32_t version = 0; // 0..3 or NOTIFYICON_VERSION_4 (4)
    uint32_t state = 0;   // NIS_HIDDEN, NIS_SHAREDICON
    GUID guid{};
    bool has_guid = false;
    std::wstring exe_path;
    std::wstring tooltip;
    DecodedIconBitmap icon_bitmap;
    uint64_t last_update_tick_ms = 0;
    bool restored_from_snapshot = false;
    uint32_t snapshot_owner_pid = 0;

    [[nodiscard]] bool IsHidden() const noexcept {
        return (state & NIS_HIDDEN) != 0;
    }
};

enum class TrayChangeType : uint8_t {
    Added = 0,
    Modified = 1,
    Deleted = 2,
    VersionChanged = 3,
    ZombieReaped = 4,
};

struct TrayBalloonNotification {
    TrayItemKey key;
    HWND owner_hwnd = nullptr;
    uint32_t uid = 0;
    uint32_t callback_message = 0;
    uint32_t version = 0;
    uint32_t info_flags = 0;
    std::wstring app_name;
    std::wstring app_id;
    std::wstring title;
    std::wstring body;
    DecodedIconBitmap icon_bitmap;
};

// ============================================================================
// TrayProtocolParser: TrayNotifyWnd Anchor, Deep-Copy Unpacker & Reaper
// ============================================================================

class TrayProtocolParser {
public:
    using TrayChangedCallback =
        std::function<void(TrayChangeType change_type, const TrayIconEntry& entry)>;

    using TrayBalloonCallback =
        std::function<void(const TrayBalloonNotification& balloon)>;

    // Callback queried on WM_COPYDATA (dwData = 3, Shell_NotifyIconGetRect).
    // Should return the icon's real screen RECT if the overflow flyout is currently open,
    // or the chevron ('^') button's screen RECT on the taskbar if closed.
    using IconRectQueryCallback =
        std::function<RectI(const TrayIconEntry& entry)>;

    TrayProtocolParser() = default;
    ~TrayProtocolParser() noexcept;

    TrayProtocolParser(const TrayProtocolParser&) = delete;
    TrayProtocolParser& operator=(const TrayProtocolParser&) = delete;
    TrayProtocolParser(TrayProtocolParser&&) = delete;
    TrayProtocolParser& operator=(TrayProtocolParser&&) = delete;

    // Creates the internal "TrayNotifyWnd" anchor child window inside Shell_TrayWnd.
    // Pass preserve_entries = true when rebinding to a recreated Shell_TrayWnd (e.g. primary
    // display switch) so active tray icons from apps that ignore TaskbarCreated are kept intact.
    bool InitializeAnchorChildWindow(
        HWND parent_tray_hwnd,
        const RectI& initial_bounds,
        bool preserve_entries = false);
    void Shutdown() noexcept;

    void UpdateAnchorBounds(const RectI& bounds_in_parent) noexcept;
    [[nodiscard]] HWND GetTrayNotifyHwnd() const noexcept { return tray_notify_hwnd_; }

    void SetTrayChangedCallback(TrayChangedCallback callback);
    void SetTrayBalloonCallback(TrayBalloonCallback callback);
    void SetIconRectQueryCallback(IconRectQueryCallback callback);
    void SetDefaultChevronScreenRect(const RectI& screen_rect) noexcept {
        chevron_screen_rect_ = screen_rect;
    }

    // Handles WM_COPYDATA for dwData == 1 (Shell_NotifyIcon) and dwData == 3 (Shell_NotifyIconGetRect).
    // Synchronously deep-copies HICON pixels before returning.
    [[nodiscard]] std::optional<LRESULT> HandleCopyData(
        HWND receiver_hwnd, WPARAM wparam, const COPYDATASTRUCT* cds);

    // Dispatches mouse click / hover / context menu callbacks to a tray icon owner window.
    // Performs focus handoff first and formats V0~V3 vs V4 payloads.
    static bool DispatchMouseCallback(
        const TrayIconEntry& entry,
        UINT mouse_msg,
        PointI screen_pt) noexcept;

    // Cleanly dismisses an active third-party tray popup/menu on mouse-down (matching native
    // Explorer activating on click) so modal TrackPopupMenu loops exit before mouse-up dispatch.
    static void DismissActiveTrayMenuIfAny(HWND active_popup_hwnd = nullptr) noexcept;

    // Dispatches NIN_BALLOONSHOW / NIN_BALLOONUSERCLICK / NIN_BALLOONTIMEOUT / NIN_BALLOONHIDE
    // back to the tray icon owner window in V0~V3 or V4 payload format.
    static void DispatchBalloonEvent(
        HWND owner_hwnd,
        uint32_t uid,
        uint32_t callback_message,
        uint32_t version,
        UINT nin_msg) noexcept;

    // Removes zombie icons whose owner HWND or process has terminated without NIM_DELETE.
    // Returns the number of zombie icons reaped.
    size_t ReapZombieIcons();

    // Persists / restores live tray entries across a polite Host restart (e.g. Ctrl+Alt+Shift+R)
    // so legacy apps that do not listen for TaskbarCreated (such as NeatDM) remain in the tray.
    [[nodiscard]] bool SaveRestartSnapshot(const std::wstring& snapshot_path) const noexcept;
    size_t RestoreRestartSnapshot(const std::wstring& snapshot_path);

    [[nodiscard]] const std::vector<TrayIconEntry>& GetEntries() const noexcept {
        return entries_;
    }
    [[nodiscard]] const TrayIconEntry* FindEntry(const TrayItemKey& key) const noexcept;

    // Synchronously extracts 32-bit premultiplied BGRA pixel data from an HICON.
    [[nodiscard]] static DecodedIconBitmap ExtractIconBgraPixels(HICON icon) noexcept;

    // Helper implementing coordinate fallback rule for Shell_NotifyIconGetRect
    [[nodiscard]] static RectI ResolveTrayIconScreenRect(
        bool is_overflow_flyout_open,
        const RectI& icon_rect_in_flyout,
        const RectI& chevron_button_screen_rect) noexcept {
        if (is_overflow_flyout_open && !icon_rect_in_flyout.IsEmpty()) {
            return icon_rect_in_flyout;
        }
        return chevron_button_screen_rect;
    }

private:
    [[nodiscard]] LRESULT HandleNotifyIconCommand(const COPYDATASTRUCT* cds);
    [[nodiscard]] LRESULT HandleNotifyIconGetRect(const COPYDATASTRUCT* cds) const noexcept;

    [[nodiscard]] const TrayIconEntry* FindEntryWithFallback(
        const TrayItemKey& key, bool allow_hwnd_uid_fallback) const noexcept;
    TrayIconEntry* FindEntryMutable(
        const TrayItemKey& key, bool allow_hwnd_uid_fallback = false) noexcept;
    [[nodiscard]] size_t CountIconsForProcess(DWORD owner_pid) const noexcept;
    static void AcknowledgeSilentBalloonNotification(const TrayIconEntry& entry) noexcept;

    HWND parent_tray_hwnd_ = nullptr;
    HWND tray_notify_hwnd_ = nullptr;
    RectI chevron_screen_rect_{0, 0, 32, 32};
    std::vector<TrayIconEntry> entries_;
    TrayChangedCallback changed_callback_;
    TrayBalloonCallback balloon_callback_;
    IconRectQueryCallback rect_query_callback_;
};

} // namespace liteshell::os

namespace liteshell {
using os::DecodedIconBitmap;
using os::ScopedIconHandle;
using os::TrayBalloonNotification;
using os::TrayChangeType;
using os::TrayIconEntry;
using os::TrayItemKey;
using os::TrayProtocolParser;
} // namespace liteshell
