#pragma once

#include "os/pch.h"
#include "core/bus/IShellModule.h"
#include <typeindex>

namespace liteshell::events {

// ============================================================================
// 7.2.3 Cross-Module EventBus Payload Enumerations & Structures
// ============================================================================

enum class FlyoutKind : uint8_t {
    None = 0,
    StartMenu,
    Calendar,
    QuickSettings,
    WinXMenu,
    TrayOverflow,
    Launcher,
    Clipboard,
    RunDialog,
    OpenWithDialog,
    SettingsDialog,
    AltTabSwitcher,
    TaskView,
};

enum class FlyoutToggleMode : uint8_t {
    Toggle = 0,
    OpenOnly,
    CloseOnly,
};

enum class QuickSettingsTargetPage : uint8_t {
    Main = 0,
    Wifi,
    Bluetooth,
    AudioOutput,
    Projection,
    Hotspot,
    Cast,
    NightLight,
    KeepAwake,
    Accessibility,
};

enum class SettingsTargetTab : uint8_t {
    KeepCurrent = 0,
    Personalization,
    TaskbarAndPanels,
    Display,
    Devices,
    Network,
    TimeAndLanguage,
    Security,
    WindowsUpdate,
    About,
    Launcher,
    LiteShell,
};

enum class SettingsTargetSection : uint8_t {
    None = 0,
    Bottom,
    Updates,
    Notifications,
};

enum class PinTargetArea : uint32_t {
    None        = 0,
    StartMenu   = 1u << 0,
    Taskbar     = 1u << 1,
    QuickAccess = 1u << 2,
};

[[nodiscard]] constexpr uint32_t operator|(PinTargetArea lhs, PinTargetArea rhs) noexcept {
    return static_cast<uint32_t>(lhs) | static_cast<uint32_t>(rhs);
}

[[nodiscard]] constexpr uint32_t operator|(uint32_t lhs, PinTargetArea rhs) noexcept {
    return lhs | static_cast<uint32_t>(rhs);
}

[[nodiscard]] constexpr bool HasPinTargetArea(uint32_t mask, PinTargetArea area) noexcept {
    return (mask & static_cast<uint32_t>(area)) != 0;
}

enum class PinAction : uint8_t {
    Pin = 0,
    Unpin,
    Toggle,
    Reorder,
};

enum class DesktopChangeKind : uint8_t {
    ItemAdded = 0,
    ItemRemoved,
    ItemRenamed,
    ItemRestored,
    FullRefresh,
    BatchDelta,
};

enum class MiniOsdKind : uint8_t {
    Volume = 0,
    Brightness,
    Muted,
    ToastWarning,
    ToastError,
    ToastSuccess,
    Workspace,
};

enum class WorkspaceActionKind : uint8_t {
    ToggleOverview = 0,
    SwitchPrev,
    SwitchNext,
    Create,
    CloseCurrent,
};

enum class NotificationToastSource : uint8_t {
    WinRtToast = 0,
    TrayBalloon = 1,
    InternalAction = 2,
};

enum class TaskbarVisibilityMode : uint8_t {
    AlwaysVisible = 0, // "always_visible" (48 DIP)
    HalfHidden,        // "half_hidden" (24 DIP)
    AutoHide,          // "auto_hide" (0 DIP)
};

[[nodiscard]] constexpr TaskbarVisibilityMode ParseTaskbarVisibilityMode(
    std::string_view mode_str) noexcept {
    auto eq_icase = [](std::string_view a, std::string_view b) constexpr noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            char ca = a[i];
            char cb = b[i];
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
            if (ca != cb) return false;
        }
        return true;
    };
    if (eq_icase(mode_str, "half_hidden")) {
        return TaskbarVisibilityMode::HalfHidden;
    }
    if (eq_icase(mode_str, "auto_hide")) {
        return TaskbarVisibilityMode::AutoHide;
    }
    return TaskbarVisibilityMode::AlwaysVisible;
}

[[nodiscard]] constexpr std::string_view ToTaskbarVisibilityModeString(
    TaskbarVisibilityMode mode) noexcept {
    switch (mode) {
        case TaskbarVisibilityMode::HalfHidden:
            return "half_hidden";
        case TaskbarVisibilityMode::AutoHide:
            return "auto_hide";
        case TaskbarVisibilityMode::AlwaysVisible:
        default:
            return "always_visible";
    }
}

enum class OcclusionState : uint8_t {
    Normal = 0,
    MaximizedCovered,
    FullscreenExclusiveGame,
    FullscreenRemoteOrVm,
};

enum class WindowBatchArrangeMode : uint8_t {
    ToggleShowDesktop = 0,    // Win+D
    MinimizeAll,              // Win+M
    RestoreAll,               // Win+Shift+M
    ToggleMinimizeOthers,     // Win+Home
};

enum class SlotModifier : uint8_t {
    None = 0,  // Toggle or launch
    Shift,     // New instance
    Ctrl,      // MRU window cycle
    Alt,       // Jump list / context menu
};

struct MonitorDescriptor {
    HMONITOR monitor{nullptr};
    std::wstring deviceId;
    RECT physicalRect{};
    RECT workAreaRect{};
    uint32_t dpi{kDefaultSystemDpi};
    bool isPrimary{false};
    bool isPortrait{false};
};

// ----------------------------------------------------------------------------
// 1. Transient Flyout Mutual Exclusion & Invocation
// ----------------------------------------------------------------------------

struct RequestToggleFlyoutEvent {
    FlyoutKind target{FlyoutKind::None};
    FlyoutToggleMode mode{FlyoutToggleMode::Toggle};
    HMONITOR anchorMonitor{nullptr};
    RECT anchorButtonRect{};
    bool fromKeyboard{false};
    QuickSettingsTargetPage quickSettingsPage{QuickSettingsTargetPage::Main};
    SettingsTargetTab settingsTab{SettingsTargetTab::KeepCurrent};
    SettingsTargetSection settingsSection{SettingsTargetSection::None};
    std::string settingsAnchorKey{};
    bool scrollToBottom{false};
};

struct FlyoutVisibilityChangedEvent {
    FlyoutKind source{FlyoutKind::None};
    bool isVisible{false};
    HMONITOR monitor{nullptr};
    uint64_t timestampMs{0};
};

struct RequestDismissAllFlyoutsEvent {
    FlyoutKind except{FlyoutKind::None};
};

struct RequestIdleMemoryTrimEvent {
    uint32_t delayMs{2500};
};

// ----------------------------------------------------------------------------
// 2. File Manager Global Navigation & Item Selection
// ----------------------------------------------------------------------------

struct RequestNavigateAndSelectEvent {
    std::wstring folderOrVirtualPath;
    std::vector<std::wstring> selectItemPaths;
    bool forceNewWindow{false};
    bool openInNewTab{true};
    HMONITOR preferredMonitor{nullptr};
};

// ----------------------------------------------------------------------------
// 3. Pinned Items & Shared Shell View Synchronization
// ----------------------------------------------------------------------------

struct RequestPinItemMutationEvent {
    PinTargetArea area{PinTargetArea::StartMenu};
    PinAction action{PinAction::Pin};
    std::wstring targetPathOrAumid;
    std::wstring displayName;
};

struct PinnedItemsChangedEvent {
    uint32_t affectedAreasMask{0}; // Bitmask of PinTargetArea
};

struct ShellViewOptionsChangedEvent {
    bool showFileExtensions{true};
    bool showHiddenFiles{false};
    bool showSuperHiddenFiles{false};
};

struct ItemCheckboxesChangedEvent {
    bool showItemCheckboxes{false};
};

struct DesktopChangeDeltaEntry {
    DesktopChangeKind kind{DesktopChangeKind::ItemAdded};
    std::wstring oldName;
    std::wstring newName;
    bool isPublicDesktop{false};
};

struct DesktopNamespaceChangedEvent {
    DesktopChangeKind kind{DesktopChangeKind::FullRefresh};
    std::wstring oldName;
    std::wstring newName;
    bool isPublicDesktop{false};
    std::vector<DesktopChangeDeltaEntry> batch;
};

struct RecycleBinStateChangedEvent {
    bool isEmpty{true};
    uint64_t itemCount{0};
};

// ----------------------------------------------------------------------------
// 4. Mini OSD Capsule Feedback
// ----------------------------------------------------------------------------

struct ShowMiniOsdEvent {
    MiniOsdKind kind{MiniOsdKind::Volume};
    int32_t valuePercent{0};
    std::wstring messageText;
    uint32_t durationMs{1500};
};

struct RequestWorkspaceActionEvent {
    WorkspaceActionKind action{WorkspaceActionKind::ToggleOverview};
    HMONITOR anchorMonitor{nullptr};
    bool fromKeyboard{true};
};

struct WorkspaceStateChangedEvent {
    uint32_t activeWorkspaceId{1};
    uint32_t activeWorkspaceIndex{0};
    uint32_t workspaceCount{1};
    std::wstring activeWorkspaceName;
};

struct ShowNotificationToastEvent {
    NotificationToastSource source{NotificationToastSource::WinRtToast};
    uint32_t winrtId{0};
    HWND trayOwnerHwnd{nullptr};
    uint32_t trayUid{0};
    uint32_t trayCallbackMsg{0};
    uint32_t trayVersion{0};
    uint32_t infoFlags{0};
    std::wstring appName;
    std::wstring appId;
    std::wstring title;
    std::wstring body;
    std::wstring launchArgs;
    std::wstring activationType;
    bool audioSilent{false};
    std::wstring audioSrc;
    uint64_t createdFileTime{0};
    int32_t iconWidth{0};
    int32_t iconHeight{0};
    uint64_t iconHash{0};
    std::shared_ptr<const std::vector<uint8_t>> iconBgra;
};

struct DismissNotificationToastEvent {
    uint32_t winrtId{0};
};

struct NotificationCenterStateChangedEvent {
    bool doNotDisturb{false};
    uint32_t unreadCount{0};
    uint32_t totalCount{0};
};

// ----------------------------------------------------------------------------
// 5. Display Topology, Occlusion & WorkArea Coordination
// ----------------------------------------------------------------------------

struct DisplayTopologyChangedEvent {
    std::vector<MonitorDescriptor> monitors;
};

struct WorkAreaChangedEvent {
    HMONITOR monitor{nullptr};
    RECT newWorkArea{};
    TaskbarVisibilityMode taskbarMode{TaskbarVisibilityMode::AlwaysVisible};
};

struct MonitorOcclusionChangedEvent {
    HMONITOR monitor{nullptr};
    OcclusionState state{OcclusionState::Normal};
};

// ----------------------------------------------------------------------------
// 6. Taskbar & Window Arrangement Coordination
// ----------------------------------------------------------------------------

struct RequestShowDesktopToggleEvent {
    WindowBatchArrangeMode mode{WindowBatchArrangeMode::ToggleShowDesktop};
};

struct RequestTaskbarSlotActionEvent {
    uint8_t slotIndex{0}; // 0~9 corresponding to taskbar slots 1~10
    SlotModifier mod{SlotModifier::None};
};

struct RequestMicMuteToggleEvent {
    HMONITOR anchorMonitor{nullptr};
};

enum class CustomDragSnapAction : uint8_t {
    None = 0,
    MaximizeOnMonitor = 1,
    SnapToZone = 2,
};

struct CustomDragSnapOutcome {
    CustomDragSnapAction action{CustomDragSnapAction::None};
    HMONITOR monitor{nullptr};
    RectI workAreaRect{};
    RectF zoneRatio{};
    bool isEdgeHalfSnap{false};
};

struct CustomWindowSnapDragBeginEvent {
    PointI startCursorScreenPx{};
};

struct CustomWindowSnapDragUpdateEvent {
    PointI cursorScreenPx{};
    bool suppressSnap{false};
};

struct CustomWindowSnapDragEndEvent {
    PointI cursorScreenPx{};
    bool cancelled{false};
    CustomDragSnapOutcome* outOutcome{nullptr};
};

struct ApplyCustomWindowSnapEvent {
    HWND hwnd{nullptr};
    CustomDragSnapOutcome outcome{};
    RectI fallbackRestoreRect{};
    bool clearOnly{false};
    RectI* outPreSnapRestoreRect{nullptr};
};

// ----------------------------------------------------------------------------
// 7. Infrastructure, Theme Hot-Reload & Device Recovery
// ----------------------------------------------------------------------------

struct ThemeAndMaterialChangedEvent {
    bool isDarkMode{true};
    uint32_t accentColorRgba{0x0078D4FFu};
    bool wallpaperChanged{false};
    bool shortcutArrowChanged{false};
    bool materialChanged{true};
    bool uiPaletteChanged{true};
};

struct DesktopWallpaperThumbUpdatedEvent {
    uint64_t generation{0};
};

struct D2DDeviceLostRecoveredEvent {
    uint64_t deviceGenerationId{0};
};

struct ConfigReloadedEvent {
    ConfigReloadDomain domainMask{ConfigReloadDomain::None};
};

struct SystemStatusChangedEvent {};

struct PowerSaverPolicyChangedEvent {
    bool thresholdChanged{false};
};

struct TabletPostureChangedEvent {
    bool isTabletPosture{false};
};

struct PrivacyUsageChangedEvent {};

struct PrivacyConsentChangedEvent {};

// ----------------------------------------------------------------------------
// 8. Transient Screen Capture, Screen Recording & Text Extraction (OCR)
// ----------------------------------------------------------------------------

enum class ScreenCaptureKind : uint8_t {
    Snip = 0,
    Record = 1,
    TextExtract = 2,
    FullScreenSave = 3,
};

struct RequestScreenCaptureEvent {
    ScreenCaptureKind kind{ScreenCaptureKind::Snip};
};

// ----------------------------------------------------------------------------
// 9. Custom Open-With Dialog & File Association Change Notification
// ----------------------------------------------------------------------------

struct RequestOpenWithDialogEvent {
    std::wstring filePath;
    HMONITOR preferredMonitor{nullptr};
};

struct FileAssociationChangedEvent {
    std::wstring extensionLower; // e.g. L".7z"
};

struct ShellItemIconChangedEvent {
    std::vector<std::wstring> paths; // Empty = global icon refresh (e.g. SHCNE_UPDATEIMAGE)
};

struct ShellDriveTopologyChangedEvent {
    DWORD arrival_mask = 0;       // Bitmask of drive letters added or media inserted
    DWORD removal_mask = 0;       // Bitmask of drive letters removed or media ejected
    bool is_media_change = false; // True for SHCNE_MEDIAINSERTED / SHCNE_MEDIAREMOVED
};

struct ShellThisPcNamespaceChangedEvent {
    std::vector<std::wstring> changed_clsids; // Empty = full refresh
};

struct ShellPortableDevicesChangedEvent {
    std::vector<std::wstring> changed_device_tokens; // Empty = full refresh
};

struct ShellDriveLabelChangedEvent {
    wchar_t drive_letter = 0; // Uppercase drive letter (A-Z)
    std::wstring new_label;   // Committed raw volume label (empty = default display name)
};

struct ShellPathMovedPair {
    std::wstring old_path;
    std::wstring new_path;
    bool is_directory = true;
};

struct ShellPathsRenamedOrMovedEvent {
    std::vector<ShellPathMovedPair> pairs;
};

// ----------------------------------------------------------------------------
// 10. Shell Settings, Uninstall Confirmation & Controlled Host Exit Requests
// ----------------------------------------------------------------------------

struct RequestShellUninstallEvent {
    HMONITOR preferredMonitor{nullptr};
};

struct RequestHostExitEvent {
    HostExitCode exitCode{HostExitCode::RestartRequested};
};

} // namespace liteshell::events

namespace liteshell::core {

// ============================================================================
// Type-Safe Publish/Subscribe EventBus with Main-Thread Dispatch Channel
// ============================================================================

class EventBus {
public:
    using SubscriptionId = uint64_t;
    inline static constexpr SubscriptionId kInvalidSubscriptionId = 0;

    class ScopedSubscription {
    public:
        ScopedSubscription() noexcept = default;
        ScopedSubscription(EventBus* bus, SubscriptionId id) noexcept
            : bus_(bus), id_(id) {}

        ~ScopedSubscription() {
            Reset();
        }

        ScopedSubscription(const ScopedSubscription&) = delete;
        ScopedSubscription& operator=(const ScopedSubscription&) = delete;

        ScopedSubscription(ScopedSubscription&& other) noexcept
            : bus_(std::exchange(other.bus_, nullptr)),
              id_(std::exchange(other.id_, kInvalidSubscriptionId)) {}

        ScopedSubscription& operator=(ScopedSubscription&& other) noexcept {
            if (this != &other) {
                Reset();
                bus_ = std::exchange(other.bus_, nullptr);
                id_ = std::exchange(other.id_, kInvalidSubscriptionId);
            }
            return *this;
        }

        void Reset() noexcept {
            if (bus_ != nullptr && id_ != kInvalidSubscriptionId) {
                bus_->Unsubscribe(id_);
            }
            bus_ = nullptr;
            id_ = kInvalidSubscriptionId;
        }

        [[nodiscard]] SubscriptionId GetId() const noexcept { return id_; }
        [[nodiscard]] explicit operator bool() const noexcept {
            return bus_ != nullptr && id_ != kInvalidSubscriptionId;
        }

    private:
        EventBus* bus_{nullptr};
        SubscriptionId id_{kInvalidSubscriptionId};
    };

    EventBus();
    ~EventBus();

    EventBus(const EventBus&) = delete;
    EventBus& operator=(const EventBus&) = delete;

    // Binds the calling thread as the main UI thread and creates an internal HWND_MESSAGE
    // dispatch window so PostToMainThread<T> automatically wakes the Win32 message pump.
    bool BindMainThread();

    // Optional external main-thread wake callback (in addition to HWND_MESSAGE).
    void SetMainThreadDispatcher(std::function<void(std::function<void()>)> dispatcher);

    // Cleans up subscriptions, queued events, and the internal message-only window.
    void Shutdown() noexcept;

    [[nodiscard]] DWORD GetMainThreadId() const noexcept {
        return main_thread_id_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsMainThread() const noexcept {
        return ::GetCurrentThreadId() == GetMainThreadId();
    }

    // Subscribes a strongly-typed callback for EventT.
    template <typename EventT>
    SubscriptionId Subscribe(std::function<void(const EventT&)> callback) {
        if (!callback) {
            return kInvalidSubscriptionId;
        }

        ErasedCallback erased = [cb = std::move(callback)](const void* payload) {
            cb(*static_cast<const EventT*>(payload));
        };
        return SubscribeErased(std::type_index(typeid(EventT)), std::move(erased));
    }

    template <typename EventT>
    [[nodiscard]] ScopedSubscription SubscribeScoped(std::function<void(const EventT&)> callback) {
        return ScopedSubscription(this, Subscribe<EventT>(std::move(callback)));
    }

    void Unsubscribe(SubscriptionId id) noexcept;

    // Synchronously dispatches EventT to all active subscribers on the current (main UI) thread.
    // Re-entrant safe: takes a snapshot of callbacks before invoking outside the lock.
    template <typename EventT>
    void Publish(const EventT& event) {
        PublishErased(std::type_index(typeid(EventT)), &event);
    }

    // Marshals EventT from any background thread (MTA/STA/Watcher) to the main UI thread.
    template <typename EventT>
    void PostToMainThread(EventT event) {
        PostCallbackToMainThread([this, ev = std::move(event)]() {
            this->Publish<EventT>(ev);
        });
    }

    // Posts an arbitrary task to run on the main UI thread.
    void PostCallbackToMainThread(std::function<void()> task);

    // Explicitly drains all pending events queued via PostToMainThread.
    // Automatically called by the internal HWND_MESSAGE window proc on WM_APP+0x45.
    size_t DrainPostedEvents();

private:
    using ErasedCallback = std::function<void(const void*)>;

    struct SubscriberSlot {
        SubscriptionId id{kInvalidSubscriptionId};
        std::type_index type{typeid(void)};
        std::atomic<bool> active{true};
        ErasedCallback callback;

        SubscriberSlot(SubscriptionId sub_id, std::type_index sub_type, ErasedCallback cb)
            : id(sub_id), type(sub_type), callback(std::move(cb)) {}
    };

    SubscriptionId SubscribeErased(std::type_index type, ErasedCallback callback);
    void PublishErased(std::type_index type, const void* payload);

    bool EnsureDispatchWindowCreated() noexcept;
    void DestroyDispatchWindow() noexcept;
    static LRESULT CALLBACK DispatchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;

    mutable std::shared_mutex subscribers_mutex_;
    std::unordered_map<std::type_index, std::vector<std::shared_ptr<SubscriberSlot>>> subscribers_by_type_;
    std::unordered_map<SubscriptionId, std::type_index> id_to_type_;
    std::atomic<SubscriptionId> next_subscription_id_{1};

    std::atomic<DWORD> main_thread_id_{0};
    std::atomic<HWND> dispatch_hwnd_{nullptr};
    std::atomic<bool> shutting_down_{false};

    std::mutex queue_mutex_;
    bool wake_message_pending_{false};
    std::vector<std::function<void()>> posted_tasks_;
    std::function<void(std::function<void()>)> custom_dispatcher_;
};

} // namespace liteshell::core

namespace liteshell {
using core::EventBus;
using events::ConfigReloadedEvent;
using events::D2DDeviceLostRecoveredEvent;
using events::DesktopChangeKind;
using events::DesktopNamespaceChangedEvent;
using events::DismissNotificationToastEvent;
using events::DisplayTopologyChangedEvent;
using events::FileAssociationChangedEvent;
using events::ShellItemIconChangedEvent;
using events::ShellDriveTopologyChangedEvent;
using events::FlyoutKind;
using events::FlyoutToggleMode;
using events::FlyoutVisibilityChangedEvent;
using events::MiniOsdKind;
using events::MonitorDescriptor;
using events::MonitorOcclusionChangedEvent;
using events::NotificationCenterStateChangedEvent;
using events::NotificationToastSource;
using events::OcclusionState;
using events::PinAction;
using events::PinnedItemsChangedEvent;
using events::PinTargetArea;
using events::RecycleBinStateChangedEvent;
using events::RequestDismissAllFlyoutsEvent;
using events::RequestIdleMemoryTrimEvent;
using events::RequestNavigateAndSelectEvent;
using events::RequestOpenWithDialogEvent;
using events::RequestHostExitEvent;
using events::RequestPinItemMutationEvent;
using events::RequestShellUninstallEvent;
using events::RequestShowDesktopToggleEvent;
using events::RequestScreenCaptureEvent;
using events::RequestMicMuteToggleEvent;
using events::RequestTaskbarSlotActionEvent;
using events::RequestToggleFlyoutEvent;
using events::RequestWorkspaceActionEvent;
using events::ScreenCaptureKind;
using events::ItemCheckboxesChangedEvent;
using events::ShellViewOptionsChangedEvent;
using events::ShowMiniOsdEvent;
using events::ShowNotificationToastEvent;
using events::SlotModifier;
#ifndef LITESHELL_TASKBAR_VISIBILITY_MODE_USING_DEFINED
#define LITESHELL_TASKBAR_VISIBILITY_MODE_USING_DEFINED
using events::TaskbarVisibilityMode;
#endif
using events::ThemeAndMaterialChangedEvent;
using events::DesktopWallpaperThumbUpdatedEvent;
using events::WindowBatchArrangeMode;
using events::WorkAreaChangedEvent;
using events::WorkspaceActionKind;
using events::WorkspaceStateChangedEvent;
} // namespace liteshell
