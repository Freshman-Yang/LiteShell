#pragma once

#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"

namespace liteshell::os {

// ============================================================================
// 3.2.2 ITaskbarList3 / ITaskbarList4 Protocol Unpacker (WM_COPYDATA dwData=2)
// ============================================================================

enum class TaskbarProgressState : uint32_t {
    NoProgress = 0x0,    // TBPF_NOPROGRESS
    Indeterminate = 0x1, // TBPF_INDETERMINATE
    Normal = 0x2,        // TBPF_NORMAL
    Error = 0x4,         // TBPF_ERROR
    Paused = 0x8,        // TBPF_PAUSED
};

enum class TaskbarListCommand : uint32_t {
    Unknown = 0,
    RegisterTab = 1,
    UnregisterTab = 2,
    SetTabOrder = 3,
    SetTabActive = 4,
    ThumbBarAddButtons = 5,
    ThumbBarUpdateButtons = 6,
    ThumbBarSetImageList = 7,
    SetOverlayIcon = 8,
    SetProgressValue = 9,
    SetProgressState = 10,
    SetThumbnailTooltip = 11,
    SetThumbnailClip = 12,
    SetTabProperties = 13,
};

struct TaskbarOverlayIconInfo {
    DecodedIconBitmap icon_bitmap;
    std::wstring description;

    [[nodiscard]] bool HasOverlay() const noexcept {
        return icon_bitmap.IsValid();
    }
};

inline static constexpr size_t kMaxThumbBarButtons = 7;
inline static constexpr uint32_t kThumbButtonInvalidBitmap = 0xFFFFFFFFu;
inline static constexpr uint32_t kThumbBarClickCommandCode = 0x1800u; // THBN_CLICKED

struct TaskbarThumbButton {
    uint32_t id = 0;
    uint32_t mask = 0; // THUMBBUTTONMASK
    uint32_t bitmap_index = kThumbButtonInvalidBitmap;
    bool use_custom_icon = false;
    DecodedIconBitmap custom_icon;
    std::wstring tooltip;
    uint32_t flags = 0; // THUMBBUTTONFLAGS (THBF_*)

    [[nodiscard]] bool IsHidden() const noexcept { return (flags & 0x0008u) != 0; }
    [[nodiscard]] bool IsDisabled() const noexcept { return (flags & 0x0001u) != 0; }
    [[nodiscard]] bool IsNonInteractive() const noexcept { return (flags & 0x0010u) != 0; }
    [[nodiscard]] bool IsDismissOnClick() const noexcept { return (flags & 0x0002u) != 0; }
    [[nodiscard]] bool IsNoBackground() const noexcept { return (flags & 0x0004u) != 0; }
};

struct ResolvedThumbButton {
    uint32_t id = 0;
    DecodedIconBitmap icon;
    std::wstring tooltip;
    uint32_t flags = 0;

    [[nodiscard]] bool IsHidden() const noexcept { return (flags & 0x0008u) != 0; }
    [[nodiscard]] bool IsDisabled() const noexcept { return (flags & 0x0001u) != 0; }
    [[nodiscard]] bool IsNonInteractive() const noexcept { return (flags & 0x0010u) != 0; }
    [[nodiscard]] bool IsDismissOnClick() const noexcept { return (flags & 0x0002u) != 0; }
    [[nodiscard]] bool IsNoBackground() const noexcept { return (flags & 0x0004u) != 0; }
    [[nodiscard]] bool IsClickable() const noexcept {
        return !IsHidden() && !IsDisabled() && !IsNonInteractive();
    }
};

struct TaskbarWindowProgressEntry {
    HWND hwnd = nullptr;
    HWND parent_mdi_hwnd = nullptr; // From ITaskbarList3::RegisterTab(hwndTab, hwndMDI)
    TaskbarProgressState state = TaskbarProgressState::NoProgress;
    uint64_t completed = 0;
    uint64_t total = 0;
    float normalized_ratio = 0.0f; // Clamped [0.0f, 1.0f]
    TaskbarProgressState last_notified_state = TaskbarProgressState::NoProgress;
    float last_notified_ratio = -1.0f;
    TaskbarOverlayIconInfo overlay;
    std::wstring thumbnail_tooltip;
    std::optional<RectI> thumbnail_clip;
    uint32_t tab_properties = 0; // ITaskbarList4 STPFLAG (STPF_*)
    bool has_tab_properties = false;
    uint64_t tab_order_seq = 0;  // Monotonic RegisterTab / SetTabActive order for deterministic selection
    std::vector<DecodedIconBitmap> thumb_image_list;
    std::vector<TaskbarThumbButton> thumb_buttons;
    uint64_t thumb_bar_revision = 0;

    [[nodiscard]] std::vector<ResolvedThumbButton> ResolveVisibleThumbButtons() const;
};

struct TaskbarListEvent {
    TaskbarListCommand command = TaskbarListCommand::Unknown;
    HWND hwnd = nullptr;
    HWND related_hwnd = nullptr; // e.g., mdi/tab parent or insert_before hwnd
    TaskbarProgressState progress_state = TaskbarProgressState::NoProgress;
    uint64_t completed = 0;
    uint64_t total = 0;
    float progress_ratio = 0.0f;
    DecodedIconBitmap overlay_bitmap;
    std::wstring text;
    RectI clip_rect{};
    bool has_clip_rect = false;
    uint32_t tab_properties = 0;
    std::vector<TaskbarThumbButton> thumb_buttons;
    std::vector<DecodedIconBitmap> thumb_image_list;
};

// ============================================================================
// TaskbarListProtocol: Dual-Channel ITaskbarList3 / ITaskbarList4 Server
//   1. Windows 10/11 ExplorerFrame.dll "TaskbandHWND" property + WM_USER+64..87
//   2. Legacy / synthetic WM_COPYDATA (dwData = 2)
// ============================================================================

class TaskbarListProtocol {
public:
    using EventCallback = std::function<void(const TaskbarListEvent&)>;

    static inline constexpr const wchar_t* kTaskbandWindowPropName = L"TaskbandHWND";
    static inline constexpr const wchar_t* kTaskListDeletedPropName = L"ITaskList_Deleted";
    static inline constexpr UINT kMsgTaskbandSetProgressValue      = WM_USER + 64; // 0x0440
    static inline constexpr UINT kMsgTaskbandSetProgressState      = WM_USER + 65; // 0x0441
    static inline constexpr UINT kMsgTaskbandRegisterTab           = WM_USER + 67; // 0x0443
    static inline constexpr UINT kMsgTaskbandUnregisterTab         = WM_USER + 68; // 0x0444
    static inline constexpr UINT kMsgTaskbandSetTabOrder           = WM_USER + 71; // 0x0447
    static inline constexpr UINT kMsgTaskbandSetTabActive          = WM_USER + 72; // 0x0448
    static inline constexpr UINT kMsgTaskbandThumbBarAddButtons    = WM_USER + 76; // 0x044C
    static inline constexpr UINT kMsgTaskbandThumbBarUpdateButtons = WM_USER + 77; // 0x044D
    static inline constexpr UINT kMsgTaskbandThumbBarSetImageList  = WM_USER + 78; // 0x044E
    static inline constexpr UINT kMsgTaskbandSetOverlayIcon        = WM_USER + 79; // 0x044F
    static inline constexpr UINT kMsgTaskbandSetThumbnailTooltip   = WM_USER + 80; // 0x0450
    static inline constexpr UINT kMsgTaskbandSetThumbnailClip      = WM_USER + 81; // 0x0451
    static inline constexpr UINT kMsgTaskbandSetOverlayDescription = WM_USER + 85; // 0x0455
    static inline constexpr UINT kMsgTaskbandSetTabProperties      = WM_USER + 87; // 0x0457

    // ITaskbarList4::SetTabProperties STPFLAG bitmasks (shobjidl_core.h)
    static inline constexpr uint32_t kStpfNone                      = 0x00000000u;
    static inline constexpr uint32_t kStpfUseAppThumbnailAlways     = 0x00000001u;
    static inline constexpr uint32_t kStpfUseAppThumbnailWhenActive = 0x00000002u;
    static inline constexpr uint32_t kStpfUseAppPeekAlways          = 0x00000004u;
    static inline constexpr uint32_t kStpfUseAppPeekWhenActive      = 0x00000008u;

    TaskbarListProtocol() = default;
    ~TaskbarListProtocol() noexcept = default;

    TaskbarListProtocol(const TaskbarListProtocol&) = delete;
    TaskbarListProtocol& operator=(const TaskbarListProtocol&) = delete;
    TaskbarListProtocol(TaskbarListProtocol&&) = delete;
    TaskbarListProtocol& operator=(TaskbarListProtocol&&) = delete;

    void SetEventCallback(EventCallback callback);

    // Publishes/removes the "TaskbandHWND" window property on Shell_TrayWnd so
    // Windows 10/11 ExplorerFrame.dll (CLSID_TaskbarList) routes ITaskbarList3/4 IPC.
    static bool BindTaskbandProperty(HWND tray_hwnd, HWND taskband_hwnd = nullptr) noexcept;
    static void UnbindTaskbandProperty(HWND tray_hwnd) noexcept;

    // Handles Windows 10/11 ExplorerFrame.dll TaskbandHWND messages (0x0440..0x0457).
    [[nodiscard]] std::optional<LRESULT> HandleTaskbandMessage(
        HWND receiver_hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    // Handles WM_COPYDATA when cds->dwData == 2 (legacy / synthetic ITaskbarList3/4 IPC).
    [[nodiscard]] std::optional<LRESULT> HandleCopyData(
        HWND receiver_hwnd, WPARAM wparam, const COPYDATASTRUCT* cds);

    // Removes tracked state when a top-level window is destroyed.
    void RemoveWindow(HWND hwnd) noexcept;
    void PruneDeadWindows() noexcept;

    [[nodiscard]] const TaskbarWindowProgressEntry* GetWindowState(HWND hwnd) const noexcept;

    // Resolves the ThumbBar state for a tracked main window: prefers direct state on
    // main_hwnd, then explicit RegisterTab(hwndTab, main_hwnd) children, then owned/hidden
    // same-PID proxy tab windows (e.g. NetEase Cloud Music's RegisterTab thumbnail proxy).
    [[nodiscard]] const TaskbarWindowProgressEntry* FindThumbBarStateForWindow(
        HWND main_hwnd,
        DWORD main_pid,
        bool allow_same_pid_fallback) const noexcept;

    // Resolves an ITaskbarList3/4 RegisterTab / proxy window that can provide a custom
    // DWM iconic thumbnail (e.g. NetEase Cloud Music's album-art proxy HWND) for main_hwnd.
    // Returns nullptr if main_hwnd has no live proxy tab window.
    [[nodiscard]] const TaskbarWindowProgressEntry* FindThumbnailProxyStateForWindow(
        HWND main_hwnd,
        DWORD main_pid,
        bool allow_same_pid_fallback) const noexcept;

    // Stateless parser for unit testing or external inspection.
    [[nodiscard]] static std::optional<TaskbarListEvent> ParseCopyDataPayload(
        const COPYDATASTRUCT* cds);

private:
    void ApplyParsedEvent(TaskbarListEvent& ev, HICON raw_overlay_icon);
    TaskbarWindowProgressEntry* TryGetOrCreateEntry(HWND hwnd);

    std::unordered_map<HWND, TaskbarWindowProgressEntry> window_states_;
    uint64_t next_tab_seq_ = 0;
    EventCallback callback_;
};

} // namespace liteshell::os

namespace liteshell {
using os::TaskbarListCommand;
using os::TaskbarListEvent;
using os::TaskbarListProtocol;
using os::TaskbarOverlayIconInfo;
using os::TaskbarProgressState;
using os::TaskbarThumbButton;
using os::ResolvedThumbButton;
using os::TaskbarWindowProgressEntry;
} // namespace liteshell
