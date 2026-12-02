#include "os/pch.h"
#include "os/protocol/TaskbarListProtocol.h"
#include "os/window/Win32Window.h"

namespace liteshell::os {

namespace {

// Wire header sent by explorerframe.dll CITaskbarList via WM_COPYDATA (dwData = 2).
// Handles in explorerframe.dll wire messages are 32-bit zero-extended DWORDs.
#pragma pack(push, 1)
struct TaskbarListWireHeader {
    uint32_t command; // TaskbarListCommand (1..13)
    uint32_t hwnd;    // Target top-level or tab HWND (32-bit handle)
};

struct TaskbarProgressValueWire {
    TaskbarListWireHeader hdr;
    uint64_t completed;
    uint64_t total;
};

struct TaskbarProgressStateWire {
    TaskbarListWireHeader hdr;
    uint32_t flags; // TBPFLAG
};

struct TaskbarOverlayIconWire {
    TaskbarListWireHeader hdr;
    uint32_t hicon; // 32-bit HICON zero-extended
    wchar_t description[260];
};

struct TaskbarTabRelationWire {
    TaskbarListWireHeader hdr;
    uint32_t related_hwnd;
};

struct TaskbarTabPropertiesWire {
    TaskbarListWireHeader hdr;
    uint32_t stp_flags;
};

struct TaskbarThumbnailClipWire {
    TaskbarListWireHeader hdr;
    BOOL has_clip;
    RECT clip_rect;
};

struct TaskbarThumbnailTooltipWire {
    TaskbarListWireHeader hdr;
    wchar_t tooltip[260];
};
#pragma pack(pop)

template <size_t N>
[[nodiscard]] std::wstring CopyBoundedWideString(const wchar_t (&buf)[N]) {
    size_t len = 0;
    while (len < N && buf[len] != L'\0') {
        ++len;
    }
    return std::wstring(buf, len);
}

constexpr size_t kMaxTrackedTaskbarWindows = 1024;
constexpr uint64_t kExplorerFrameNormalizedMax = 0xFFFEu; // 65534 scale used by ExplorerFrame.dll 0x0440
constexpr size_t kMaxSharedTooltipChars = 260;

[[nodiscard]] constexpr float ComputeRatio(uint64_t completed, uint64_t total) noexcept {
    if (total == 0) {
        return 0.0f;
    }
    if (completed >= total) {
        return 1.0f;
    }
    return static_cast<float>(static_cast<double>(completed) / static_cast<double>(total));
}

[[nodiscard]] size_t QueryMappedAvailableBytes(const void* mapped) noexcept {
    if (mapped == nullptr) {
        return 0;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(mapped, &mbi, sizeof(mbi)) != sizeof(mbi) ||
        mbi.State != MEM_COMMIT) {
        return 0;
    }
    const uintptr_t base_addr = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t ptr_addr = reinterpret_cast<uintptr_t>(mapped);
    if (ptr_addr < base_addr || mbi.RegionSize < (ptr_addr - base_addr)) {
        return 0;
    }
    return mbi.RegionSize - (ptr_addr - base_addr);
}

[[nodiscard]] std::wstring ReadSharedWideString(HANDLE h_shared) {
    if (h_shared == nullptr) {
        return {};
    }
    void* mapped = ::SHLockShared(h_shared, ::GetCurrentProcessId());
    if (mapped == nullptr) {
        return {};
    }
    std::wstring result;
    const size_t avail_bytes = QueryMappedAvailableBytes(mapped);
    const size_t max_chars =
        (std::min)(avail_bytes / sizeof(wchar_t), kMaxSharedTooltipChars);
    if (max_chars > 0) {
        const auto* chars = static_cast<const wchar_t*>(mapped);
        size_t len = 0;
        while (len < max_chars && chars[len] != L'\0') {
            ++len;
        }
        result.assign(chars, len);
    }
    (void)::SHUnlockShared(mapped);
    return result;
}

[[nodiscard]] std::optional<RECT> ReadSharedRect(HANDLE h_shared) noexcept {
    if (h_shared == nullptr) {
        return std::nullopt;
    }
    void* mapped = ::SHLockShared(h_shared, ::GetCurrentProcessId());
    if (mapped == nullptr) {
        return std::nullopt;
    }
    std::optional<RECT> out;
    if (QueryMappedAvailableBytes(mapped) >= sizeof(RECT)) {
        RECT rc{};
        std::memcpy(&rc, mapped, sizeof(RECT));
        out = rc;
    }
    (void)::SHUnlockShared(mapped);
    return out;
}

} // namespace

void TaskbarListProtocol::SetEventCallback(EventCallback callback) {
    callback_ = std::move(callback);
}

bool TaskbarListProtocol::BindTaskbandProperty(
    HWND tray_hwnd, HWND taskband_hwnd) noexcept {
    if (tray_hwnd == nullptr || !::IsWindow(tray_hwnd)) {
        return false;
    }
    const HWND target = (taskband_hwnd != nullptr) ? taskband_hwnd : tray_hwnd;
    return ::SetPropW(tray_hwnd, kTaskbandWindowPropName, target) != FALSE;
}

void TaskbarListProtocol::UnbindTaskbandProperty(HWND tray_hwnd) noexcept {
    if (tray_hwnd != nullptr && ::IsWindow(tray_hwnd)) {
        (void)::RemovePropW(tray_hwnd, kTaskbandWindowPropName);
    }
}

std::optional<TaskbarListEvent> TaskbarListProtocol::ParseCopyDataPayload(
    const COPYDATASTRUCT* cds) {
    if (cds == nullptr || cds->dwData != 2 || cds->lpData == nullptr ||
        cds->cbData < sizeof(TaskbarListWireHeader)) {
        return std::nullopt;
    }

    TaskbarListWireHeader hdr{};
    std::memcpy(&hdr, cds->lpData, sizeof(hdr));
    const auto cmd = static_cast<TaskbarListCommand>(hdr.command);
    const HWND target_hwnd = static_cast<HWND>(UlongToHandle(hdr.hwnd));

    TaskbarListEvent ev{};
    ev.command = cmd;
    ev.hwnd = target_hwnd;

    switch (cmd) {
        case TaskbarListCommand::SetProgressValue: {
            if (cds->cbData < sizeof(TaskbarProgressValueWire)) {
                return std::nullopt;
            }
            TaskbarProgressValueWire pkt{};
            std::memcpy(&pkt, cds->lpData, sizeof(pkt));
            ev.completed = pkt.completed;
            ev.total = pkt.total;
            ev.progress_ratio = ComputeRatio(pkt.completed, pkt.total);
            ev.progress_state = TaskbarProgressState::Normal;
            return ev;
        }

        case TaskbarListCommand::SetProgressState: {
            if (cds->cbData < sizeof(TaskbarProgressStateWire)) {
                return std::nullopt;
            }
            TaskbarProgressStateWire pkt{};
            std::memcpy(&pkt, cds->lpData, sizeof(pkt));
            ev.progress_state = static_cast<TaskbarProgressState>(pkt.flags & 0x0Fu);
            return ev;
        }

        case TaskbarListCommand::SetOverlayIcon: {
            if (cds->cbData < sizeof(TaskbarListWireHeader) + sizeof(uint32_t)) {
                return std::nullopt;
            }
            TaskbarOverlayIconWire pkt{};
            const size_t copy_len =
                (std::min)(static_cast<size_t>(cds->cbData), sizeof(TaskbarOverlayIconWire));
            std::memcpy(&pkt, cds->lpData, copy_len);

            const HICON raw_icon = static_cast<HICON>(UlongToHandle(pkt.hicon));
            if (raw_icon != nullptr) {
                ev.overlay_bitmap = TrayProtocolParser::ExtractIconBgraPixels(raw_icon);
            }
            ev.text = CopyBoundedWideString(pkt.description);
            return ev;
        }

        case TaskbarListCommand::RegisterTab:
        case TaskbarListCommand::SetTabOrder:
        case TaskbarListCommand::SetTabActive: {
            if (cds->cbData >= sizeof(TaskbarTabRelationWire)) {
                TaskbarTabRelationWire pkt{};
                std::memcpy(&pkt, cds->lpData, sizeof(pkt));
                ev.related_hwnd = static_cast<HWND>(UlongToHandle(pkt.related_hwnd));
            }
            return ev;
        }

        case TaskbarListCommand::UnregisterTab:
            return ev;

        case TaskbarListCommand::SetThumbnailClip: {
            if (cds->cbData >= sizeof(TaskbarThumbnailClipWire)) {
                TaskbarThumbnailClipWire pkt{};
                std::memcpy(&pkt, cds->lpData, sizeof(pkt));
                ev.has_clip_rect = (pkt.has_clip != FALSE);
                if (ev.has_clip_rect) {
                    ev.clip_rect = Win32Window::FromWin32Rect(pkt.clip_rect);
                }
            }
            return ev;
        }

        case TaskbarListCommand::SetThumbnailTooltip: {
            TaskbarThumbnailTooltipWire pkt{};
            const size_t copy_len = (std::min)(
                static_cast<size_t>(cds->cbData), sizeof(TaskbarThumbnailTooltipWire));
            std::memcpy(&pkt, cds->lpData, copy_len);
            ev.text = CopyBoundedWideString(pkt.tooltip);
            return ev;
        }

        case TaskbarListCommand::SetTabProperties: {
            if (cds->cbData >= sizeof(TaskbarTabPropertiesWire)) {
                TaskbarTabPropertiesWire pkt{};
                std::memcpy(&pkt, cds->lpData, sizeof(pkt));
                ev.tab_properties = pkt.stp_flags;
            }
            return ev;
        }

        case TaskbarListCommand::ThumbBarAddButtons:
        case TaskbarListCommand::ThumbBarUpdateButtons:
        case TaskbarListCommand::ThumbBarSetImageList:
            return ev;

        default:
            return std::nullopt;
    }
}

std::optional<LRESULT> TaskbarListProtocol::HandleTaskbandMessage(
    HWND /*receiver_hwnd*/, UINT msg, WPARAM wparam, LPARAM lparam) {
    TaskbarListEvent ev{};
    HICON raw_overlay_icon = nullptr;

    switch (msg) {
        case kMsgTaskbandSetProgressValue: {
            ev.command = TaskbarListCommand::SetProgressValue;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            const uint64_t val =
                (std::min)(static_cast<uint64_t>(lparam), kExplorerFrameNormalizedMax);
            ev.completed = val;
            ev.total = kExplorerFrameNormalizedMax;
            ev.progress_ratio = ComputeRatio(val, kExplorerFrameNormalizedMax);
            ev.progress_state = TaskbarProgressState::Normal;
            break;
        }

        case kMsgTaskbandSetProgressState: {
            ev.command = TaskbarListCommand::SetProgressState;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.progress_state =
                static_cast<TaskbarProgressState>(static_cast<uint32_t>(lparam) & 0x0Fu);
            break;
        }

        case kMsgTaskbandSetOverlayIcon: {
            ev.command = TaskbarListCommand::SetOverlayIcon;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            raw_overlay_icon = reinterpret_cast<HICON>(lparam);
            if (raw_overlay_icon != nullptr) {
                ev.overlay_bitmap = TrayProtocolParser::ExtractIconBgraPixels(raw_overlay_icon);
            }
            if (const auto* existing = GetWindowState(ev.hwnd)) {
                ev.text = existing->overlay.description;
            }
            break;
        }

        case kMsgTaskbandSetOverlayDescription: {
            const HWND hwnd = reinterpret_cast<HWND>(wparam);
            const std::wstring desc = ReadSharedWideString(reinterpret_cast<HANDLE>(lparam));
            if ((::InSendMessageEx(nullptr) & ISMEX_SEND) != 0) {
                (void)::ReplyMessage(TRUE);
            }
            if (auto* state = TryGetOrCreateEntry(hwnd)) {
                state->overlay.description = desc;
                ev.command = TaskbarListCommand::SetOverlayIcon;
                ev.hwnd = hwnd;
                ev.overlay_bitmap = state->overlay.icon_bitmap;
                ev.text = desc;
                if (callback_) {
                    callback_(ev);
                }
            }
            return TRUE;
        }

        case kMsgTaskbandSetThumbnailTooltip: {
            ev.command = TaskbarListCommand::SetThumbnailTooltip;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.text = ReadSharedWideString(reinterpret_cast<HANDLE>(lparam));
            break;
        }

        case kMsgTaskbandSetThumbnailClip: {
            ev.command = TaskbarListCommand::SetThumbnailClip;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            if (auto rc = ReadSharedRect(reinterpret_cast<HANDLE>(lparam)); rc.has_value()) {
                ev.has_clip_rect = true;
                ev.clip_rect = Win32Window::FromWin32Rect(*rc);
            }
            break;
        }

        case kMsgTaskbandRegisterTab: {
            // ExplorerFrame sends wParam = hwndTab, lParam = hwndMDI
            ev.command = TaskbarListCommand::RegisterTab;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.related_hwnd = reinterpret_cast<HWND>(lparam);
            break;
        }

        case kMsgTaskbandUnregisterTab:
            ev.command = TaskbarListCommand::UnregisterTab;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            break;

        case kMsgTaskbandSetTabOrder:
            ev.command = TaskbarListCommand::SetTabOrder;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.related_hwnd = reinterpret_cast<HWND>(lparam);
            break;

        case kMsgTaskbandSetTabActive:
            ev.command = TaskbarListCommand::SetTabActive;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.related_hwnd = reinterpret_cast<HWND>(lparam);
            break;

        case kMsgTaskbandSetTabProperties:
            ev.command = TaskbarListCommand::SetTabProperties;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.tab_properties = static_cast<uint32_t>(lparam);
            break;

        case kMsgTaskbandThumbBarAddButtons:
            ev.command = TaskbarListCommand::ThumbBarAddButtons;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            break;

        case kMsgTaskbandThumbBarUpdateButtons:
            ev.command = TaskbarListCommand::ThumbBarUpdateButtons;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            break;

        default:
            return std::nullopt;
    }

    if ((::InSendMessageEx(nullptr) & ISMEX_SEND) != 0) {
        (void)::ReplyMessage(TRUE);
    }

    ApplyParsedEvent(ev, raw_overlay_icon);
    return TRUE;
}

std::optional<LRESULT> TaskbarListProtocol::HandleCopyData(
    HWND /*receiver_hwnd*/, WPARAM /*wparam*/, const COPYDATASTRUCT* cds) {
    if (cds == nullptr || cds->dwData != 2) {
        return std::nullopt;
    }

    auto parsed = ParseCopyDataPayload(cds);
    if (!parsed.has_value()) {
        return FALSE;
    }

    HICON raw_icon = nullptr;
    if (parsed->command == TaskbarListCommand::SetOverlayIcon &&
        cds->cbData >= sizeof(TaskbarListWireHeader) + sizeof(uint32_t)) {
        uint32_t icon_u32 = 0;
        std::memcpy(
            &icon_u32,
            static_cast<const uint8_t*>(cds->lpData) + sizeof(TaskbarListWireHeader),
            sizeof(icon_u32));
        raw_icon = static_cast<HICON>(UlongToHandle(icon_u32));
    }

    ApplyParsedEvent(*parsed, raw_icon);
    return TRUE;
}

void TaskbarListProtocol::ApplyParsedEvent(
    TaskbarListEvent& ev, HICON /*raw_overlay_icon*/) {
    if (ev.command == TaskbarListCommand::UnregisterTab) {
        RemoveWindow(ev.hwnd);
        if (callback_) {
            callback_(ev);
        }
        return;
    }

    if (auto* state = TryGetOrCreateEntry(ev.hwnd)) {
        switch (ev.command) {
            case TaskbarListCommand::SetProgressValue: {
                state->completed = ev.completed;
                state->total = ev.total;
                state->normalized_ratio = ev.progress_ratio;
                if (state->state == TaskbarProgressState::NoProgress ||
                    state->state == TaskbarProgressState::Indeterminate) {
                    state->state = TaskbarProgressState::Normal;
                }
                ev.progress_state = state->state;
                const float delta = state->normalized_ratio - state->last_notified_ratio;
                const float abs_delta = (delta < 0.0f) ? -delta : delta;
                const bool at_new_endpoint =
                    (state->normalized_ratio == 0.0f || state->normalized_ratio == 1.0f) &&
                    state->normalized_ratio != state->last_notified_ratio;
                if (state->last_notified_ratio >= 0.0f &&
                    state->state == state->last_notified_state &&
                    !at_new_endpoint &&
                    abs_delta < 0.005f) {
                    return;
                }
                state->last_notified_state = state->state;
                state->last_notified_ratio = state->normalized_ratio;
                break;
            }

            case TaskbarListCommand::SetProgressState:
                if (state->state == ev.progress_state &&
                    state->last_notified_state == ev.progress_state &&
                    state->last_notified_ratio >= 0.0f) {
                    return;
                }
                state->state = ev.progress_state;
                state->last_notified_state = state->state;
                if (state->last_notified_ratio < 0.0f) {
                    state->last_notified_ratio = state->normalized_ratio;
                }
                ev.completed = state->completed;
                ev.total = state->total;
                ev.progress_ratio = state->normalized_ratio;
                break;

            case TaskbarListCommand::SetOverlayIcon:
                state->overlay.icon_bitmap = ev.overlay_bitmap;
                state->overlay.description = ev.text;
                break;

            case TaskbarListCommand::SetThumbnailTooltip:
                if (state->thumbnail_tooltip == ev.text) {
                    return;
                }
                state->thumbnail_tooltip = ev.text;
                break;

            case TaskbarListCommand::SetThumbnailClip: {
                const bool same_clip =
                    (!ev.has_clip_rect && !state->thumbnail_clip.has_value()) ||
                    (ev.has_clip_rect && state->thumbnail_clip.has_value() &&
                     state->thumbnail_clip->left == ev.clip_rect.left &&
                     state->thumbnail_clip->top == ev.clip_rect.top &&
                     state->thumbnail_clip->right == ev.clip_rect.right &&
                     state->thumbnail_clip->bottom == ev.clip_rect.bottom);
                if (same_clip) {
                    return;
                }
                if (ev.has_clip_rect) {
                    state->thumbnail_clip = ev.clip_rect;
                } else {
                    state->thumbnail_clip.reset();
                }
                break;
            }

            default:
                break;
        }
    }

    if (callback_) {
        callback_(ev);
    }
}

TaskbarWindowProgressEntry* TaskbarListProtocol::TryGetOrCreateEntry(HWND hwnd) {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return nullptr;
    }
    auto it = window_states_.find(hwnd);
    if (it != window_states_.end()) {
        return &it->second;
    }
    if (window_states_.size() >= kMaxTrackedTaskbarWindows) {
        PruneDeadWindows();
        if (window_states_.size() >= kMaxTrackedTaskbarWindows) {
            return nullptr;
        }
    }
    auto& entry = window_states_[hwnd];
    entry.hwnd = hwnd;
    return &entry;
}

void TaskbarListProtocol::RemoveWindow(HWND hwnd) noexcept {
    window_states_.erase(hwnd);
}

void TaskbarListProtocol::PruneDeadWindows() noexcept {
    std::erase_if(window_states_, [](const auto& kv) {
        return kv.first == nullptr || !::IsWindow(kv.first);
    });
}

const TaskbarWindowProgressEntry* TaskbarListProtocol::GetWindowState(
    HWND hwnd) const noexcept {
    auto it = window_states_.find(hwnd);
    if (it == window_states_.end()) {
        return nullptr;
    }
    return &it->second;
}

} // namespace liteshell::os
