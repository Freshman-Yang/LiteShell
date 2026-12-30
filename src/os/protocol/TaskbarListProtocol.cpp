#include "os/pch.h"
#include "os/protocol/TaskbarListProtocol.h"
#include "os/window/Win32Window.h"
#include <commctrl.h>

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

// Wire layout for ExplorerFrame.dll 0x044C (ThumbBarAddButtons) / 0x044D (ThumbBarUpdateButtons).
// Even on 64-bit Windows, ExplorerFrame marshals hIcon as a 32-bit zero-extended handle (540 bytes/entry).
struct TaskbarWireThumbButton {
    uint32_t dwMask;
    uint32_t iId;
    uint32_t iBitmap;
    uint32_t hIcon;
    wchar_t szTip[260];
    uint32_t dwFlags;
};
#pragma pack(pop)

static_assert(sizeof(TaskbarWireThumbButton) == 540, "Unexpected ExplorerFrame THUMBBUTTON wire size");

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
constexpr size_t kMaxThumbImageListStreamBytes = 8u * 1024u * 1024u;
constexpr int kMaxThumbImageListCount = 64;

constexpr uint32_t kThbBitmap  = 0x0001u; // THB_BITMAP
constexpr uint32_t kThbIcon    = 0x0002u; // THB_ICON
constexpr uint32_t kThbTooltip = 0x0004u; // THB_TOOLTIP
constexpr uint32_t kThbFlags   = 0x0008u; // THB_FLAGS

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

[[nodiscard]] std::wstring ParseWideStringBuffer(const uint8_t* bytes, size_t avail_bytes) {
    if (bytes == nullptr || avail_bytes < sizeof(wchar_t)) {
        return {};
    }
    const size_t max_chars =
        (std::min)(avail_bytes / sizeof(wchar_t), kMaxSharedTooltipChars);
    const auto* chars = reinterpret_cast<const wchar_t*>(bytes);
    size_t len = 0;
    while (len < max_chars && chars[len] != L'\0') {
        ++len;
    }
    return std::wstring(chars, len);
}

[[nodiscard]] std::optional<RECT> ParseRectBuffer(
    const uint8_t* bytes, size_t avail_bytes) noexcept {
    if (bytes == nullptr || avail_bytes < sizeof(RECT)) {
        return std::nullopt;
    }
    RECT rc{};
    std::memcpy(&rc, bytes, sizeof(RECT));
    return rc;
}

[[nodiscard]] std::vector<TaskbarThumbButton> ParseThumbButtonsBuffer(
    const uint8_t* bytes, size_t avail_bytes) {
    std::vector<TaskbarThumbButton> buttons;
    if (bytes == nullptr || avail_bytes < sizeof(uint32_t)) {
        return buttons;
    }
    uint32_t raw_count = 0;
    std::memcpy(&raw_count, bytes, sizeof(raw_count));
    const size_t max_by_buf = (avail_bytes - sizeof(uint32_t)) / sizeof(TaskbarWireThumbButton);
    const size_t count = (std::min)({
        static_cast<size_t>(raw_count),
        kMaxThumbBarButtons,
        max_by_buf,
    });
    buttons.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        TaskbarWireThumbButton wb{};
        std::memcpy(
            &wb,
            bytes + sizeof(uint32_t) + i * sizeof(TaskbarWireThumbButton),
            sizeof(wb));
        TaskbarThumbButton btn{};
        btn.id = wb.iId;
        btn.mask = wb.dwMask;
        btn.bitmap_index = wb.iBitmap;
        btn.flags = wb.dwFlags;
        if ((wb.dwMask & kThbTooltip) != 0) {
            btn.tooltip = CopyBoundedWideString(wb.szTip);
        }
        if ((wb.dwMask & kThbIcon) != 0) {
            const HICON raw_icon = static_cast<HICON>(UlongToHandle(wb.hIcon));
            if (raw_icon != nullptr) {
                // Must extract pixels synchronously before ReplyMessage, as ExplorerFrame
                // destroys the copied HICON as soon as SendMessage returns.
                btn.custom_icon = TrayProtocolParser::ExtractIconBgraPixels(raw_icon);
                btn.use_custom_icon = btn.custom_icon.IsValid();
            }
        }
        buttons.push_back(std::move(btn));
    }
    return buttons;
}

[[nodiscard]] std::vector<DecodedIconBitmap> ParseThumbImageListBuffer(
    const uint8_t* bytes, size_t avail_bytes) {
    std::vector<DecodedIconBitmap> images;
    if (bytes == nullptr || avail_bytes < sizeof(uint32_t)) {
        return images;
    }
    uint32_t stream_len = 0;
    std::memcpy(&stream_len, bytes, sizeof(stream_len));
    if (stream_len > 0 &&
        stream_len <= kMaxThumbImageListStreamBytes &&
        avail_bytes - sizeof(uint32_t) >= stream_len) {
        if (IStream* stm = ::SHCreateMemStream(bytes + sizeof(uint32_t), stream_len)) {
            if (HIMAGELIST himl = ::ImageList_Read(stm)) {
                const int count =
                    (std::min)(::ImageList_GetImageCount(himl), kMaxThumbImageListCount);
                if (count > 0) {
                    images.reserve(static_cast<size_t>(count));
                    for (int i = 0; i < count; ++i) {
                        DecodedIconBitmap decoded{};
                        if (HICON hicon = ::ImageList_GetIcon(himl, i, ILD_TRANSPARENT)) {
                            decoded = TrayProtocolParser::ExtractIconBgraPixels(hicon);
                            (void)::DestroyIcon(hicon);
                        }
                        images.push_back(std::move(decoded));
                    }
                }
                (void)::ImageList_Destroy(himl);
            }
            stm->Release();
        }
    }
    return images;
}

[[nodiscard]] std::wstring ReadSharedWideString(HANDLE h_shared) {
    if (h_shared == nullptr) {
        return {};
    }
    void* mapped = ::SHLockShared(h_shared, ::GetCurrentProcessId());
    if (mapped == nullptr) {
        return {};
    }
    std::wstring result = ParseWideStringBuffer(
        static_cast<const uint8_t*>(mapped), QueryMappedAvailableBytes(mapped));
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
    auto out = ParseRectBuffer(
        static_cast<const uint8_t*>(mapped), QueryMappedAvailableBytes(mapped));
    (void)::SHUnlockShared(mapped);
    return out;
}

[[nodiscard]] std::vector<TaskbarThumbButton> ReadSharedThumbButtons(HANDLE h_shared) {
    if (h_shared == nullptr) {
        return {};
    }
    void* mapped = ::SHLockShared(h_shared, ::GetCurrentProcessId());
    if (mapped == nullptr) {
        return {};
    }
    auto buttons = ParseThumbButtonsBuffer(
        static_cast<const uint8_t*>(mapped), QueryMappedAvailableBytes(mapped));
    (void)::SHUnlockShared(mapped);
    return buttons;
}

[[nodiscard]] std::vector<DecodedIconBitmap> ReadSharedThumbImageList(HANDLE h_shared) {
    if (h_shared == nullptr) {
        return {};
    }
    void* mapped = ::SHLockShared(h_shared, ::GetCurrentProcessId());
    if (mapped == nullptr) {
        return {};
    }
    auto images = ParseThumbImageListBuffer(
        static_cast<const uint8_t*>(mapped), QueryMappedAvailableBytes(mapped));
    (void)::SHUnlockShared(mapped);
    return images;
}

} // namespace

std::vector<ResolvedThumbButton> TaskbarWindowProgressEntry::ResolveVisibleThumbButtons() const {
    std::vector<ResolvedThumbButton> out;
    out.reserve(thumb_buttons.size());
    for (const auto& btn : thumb_buttons) {
        if (btn.IsHidden()) {
            continue;
        }
        ResolvedThumbButton resolved{};
        resolved.id = btn.id;
        resolved.tooltip = btn.tooltip;
        resolved.flags = btn.flags;
        if (btn.use_custom_icon) {
            resolved.icon = btn.custom_icon;
        } else if (btn.bitmap_index < thumb_image_list.size()) {
            resolved.icon = thumb_image_list[btn.bitmap_index];
        }
        out.push_back(std::move(resolved));
    }
    return out;
}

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
            return std::nullopt;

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
            ev.thumb_buttons = ReadSharedThumbButtons(reinterpret_cast<HANDLE>(lparam));
            break;

        case kMsgTaskbandThumbBarUpdateButtons:
            ev.command = TaskbarListCommand::ThumbBarUpdateButtons;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.thumb_buttons = ReadSharedThumbButtons(reinterpret_cast<HANDLE>(lparam));
            break;

        case kMsgTaskbandThumbBarSetImageList:
            ev.command = TaskbarListCommand::ThumbBarSetImageList;
            ev.hwnd = reinterpret_cast<HWND>(wparam);
            ev.thumb_image_list = ReadSharedThumbImageList(reinterpret_cast<HANDLE>(lparam));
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

            case TaskbarListCommand::RegisterTab:
                if (ev.related_hwnd != nullptr && ::IsWindow(ev.related_hwnd)) {
                    state->parent_mdi_hwnd = ev.related_hwnd;
                }
                state->tab_order_seq = ++next_tab_seq_;
                break;

            case TaskbarListCommand::SetTabActive: {
                bool changed = false;
                if (ev.related_hwnd != nullptr && ::IsWindow(ev.related_hwnd) &&
                    state->parent_mdi_hwnd == nullptr) {
                    state->parent_mdi_hwnd = ev.related_hwnd;
                    changed = true;
                }
                if (state->tab_order_seq != next_tab_seq_ || state->tab_order_seq == 0) {
                    state->tab_order_seq = ++next_tab_seq_;
                    changed = true;
                }
                if (!changed) {
                    return;
                }
                break;
            }

            case TaskbarListCommand::SetTabProperties:
                if (state->has_tab_properties && state->tab_properties == ev.tab_properties) {
                    return;
                }
                state->tab_properties = ev.tab_properties;
                state->has_tab_properties = true;
                break;

            case TaskbarListCommand::ThumbBarSetImageList:
                state->thumb_image_list = std::move(ev.thumb_image_list);
                ++state->thumb_bar_revision;
                break;

            case TaskbarListCommand::ThumbBarAddButtons: {
                state->thumb_buttons.clear();
                state->thumb_buttons.reserve(
                    (std::min)(ev.thumb_buttons.size(), kMaxThumbBarButtons));
                for (const auto& src : ev.thumb_buttons) {
                    if (state->thumb_buttons.size() >= kMaxThumbBarButtons) {
                        break;
                    }
                    TaskbarThumbButton dst{};
                    dst.id = src.id;
                    dst.mask = src.mask;
                    if ((src.mask & kThbBitmap) != 0) {
                        dst.bitmap_index = src.bitmap_index;
                    }
                    if ((src.mask & kThbIcon) != 0 && src.use_custom_icon) {
                        dst.use_custom_icon = true;
                        dst.custom_icon = src.custom_icon;
                    }
                    if ((src.mask & kThbTooltip) != 0) {
                        dst.tooltip = src.tooltip;
                    }
                    if ((src.mask & kThbFlags) != 0) {
                        dst.flags = src.flags;
                    }
                    state->thumb_buttons.push_back(std::move(dst));
                }
                ++state->thumb_bar_revision;
                break;
            }

            case TaskbarListCommand::ThumbBarUpdateButtons: {
                bool any_updated = false;
                for (const auto& upd : ev.thumb_buttons) {
                    auto btn_it = std::find_if(
                        state->thumb_buttons.begin(),
                        state->thumb_buttons.end(),
                        [&](const TaskbarThumbButton& existing) {
                            return existing.id == upd.id;
                        });
                    if (btn_it == state->thumb_buttons.end()) {
                        continue;
                    }
                    if ((upd.mask & kThbBitmap) != 0) {
                        btn_it->bitmap_index = upd.bitmap_index;
                        if ((upd.mask & kThbIcon) == 0 || !upd.use_custom_icon) {
                            btn_it->use_custom_icon = false;
                            btn_it->custom_icon = {};
                        }
                    }
                    if ((upd.mask & kThbIcon) != 0) {
                        if (upd.use_custom_icon) {
                            btn_it->use_custom_icon = true;
                            btn_it->custom_icon = upd.custom_icon;
                        } else {
                            btn_it->use_custom_icon = false;
                            btn_it->custom_icon = {};
                        }
                    }
                    if ((upd.mask & kThbTooltip) != 0) {
                        btn_it->tooltip = upd.tooltip;
                    }
                    if ((upd.mask & kThbFlags) != 0) {
                        btn_it->flags = upd.flags;
                    }
                    any_updated = true;
                }
                if (!any_updated) {
                    return;
                }
                ++state->thumb_bar_revision;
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

const TaskbarWindowProgressEntry* TaskbarListProtocol::FindThumbBarStateForWindow(
    HWND main_hwnd,
    DWORD main_pid,
    bool allow_same_pid_fallback) const noexcept {
    if (main_hwnd == nullptr) {
        return nullptr;
    }

    auto has_live_buttons = [](const TaskbarWindowProgressEntry& entry) noexcept {
        return entry.hwnd != nullptr &&
               !entry.thumb_buttons.empty() &&
               ::IsWindow(entry.hwnd) != FALSE;
    };

    // 1. Direct match on the tracked top-level window itself
    if (const auto* direct = GetWindowState(main_hwnd);
        direct != nullptr && has_live_buttons(*direct)) {
        return direct;
    }

    // 2. Explicit ITaskbarList3::RegisterTab(hwndTab, main_hwnd) proxy window
    const TaskbarWindowProgressEntry* owner_match = nullptr;
    const TaskbarWindowProgressEntry* pid_match = nullptr;
    for (const auto& [entry_hwnd, entry] : window_states_) {
        if (entry_hwnd == main_hwnd || !has_live_buttons(entry)) {
            continue;
        }
        if (entry.parent_mdi_hwnd == main_hwnd) {
            return &entry;
        }
        if (entry.parent_mdi_hwnd != nullptr) {
            continue;
        }
        if (owner_match == nullptr && ::GetWindow(entry_hwnd, GW_OWNER) == main_hwnd) {
            owner_match = &entry;
            continue;
        }
        if (allow_same_pid_fallback && main_pid != 0 && pid_match == nullptr &&
            ::IsWindowVisible(entry_hwnd) == FALSE) {
            DWORD entry_pid = 0;
            (void)::GetWindowThreadProcessId(entry_hwnd, &entry_pid);
            if (entry_pid == main_pid) {
                pid_match = &entry;
            }
        }
    }

    return (owner_match != nullptr) ? owner_match : pid_match;
}

const TaskbarWindowProgressEntry* TaskbarListProtocol::FindThumbnailProxyStateForWindow(
    HWND main_hwnd,
    DWORD main_pid,
    bool allow_same_pid_fallback) const noexcept {
    if (main_hwnd == nullptr) {
        return nullptr;
    }

    // 1. Prefer explicit ITaskbarList3::RegisterTab(hwndTab, main_hwnd) child window.
    //    Deterministic ranking across unordered_map buckets when multiple tabs exist:
    //      (a) hosts ThumbBar buttons, (b) most recently registered/activated, (c) HWND value.
    const TaskbarWindowProgressEntry* best_tab = nullptr;
    for (const auto& [entry_hwnd, entry] : window_states_) {
        if (entry_hwnd == main_hwnd || entry_hwnd == nullptr || !::IsWindow(entry_hwnd)) {
            continue;
        }
        if (entry.parent_mdi_hwnd != main_hwnd) {
            continue;
        }
        if (best_tab == nullptr) {
            best_tab = &entry;
            continue;
        }
        const bool cur_has_tb = !entry.thumb_buttons.empty();
        const bool best_has_tb = !best_tab->thumb_buttons.empty();
        if (cur_has_tb != best_has_tb) {
            if (cur_has_tb) {
                best_tab = &entry;
            }
            continue;
        }
        if (entry.tab_order_seq != best_tab->tab_order_seq) {
            if (entry.tab_order_seq > best_tab->tab_order_seq) {
                best_tab = &entry;
            }
            continue;
        }
        if (reinterpret_cast<uintptr_t>(entry_hwnd) <
            reinterpret_cast<uintptr_t>(best_tab->hwnd)) {
            best_tab = &entry;
        }
    }
    if (best_tab != nullptr) {
        return best_tab;
    }

    // 2. Fallback: if a proxy window (different from main_hwnd) registered ThumbBar buttons
    //    (e.g. app was already running before shell restart and only re-sent ThumbBar* messages),
    //    reuse that same proxy window as the candidate custom iconic thumbnail source.
    if (const auto* tb = FindThumbBarStateForWindow(main_hwnd, main_pid, allow_same_pid_fallback);
        tb != nullptr && tb->hwnd != nullptr && tb->hwnd != main_hwnd && ::IsWindow(tb->hwnd)) {
        return tb;
    }

    return nullptr;
}

} // namespace liteshell::os
