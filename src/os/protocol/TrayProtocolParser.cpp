#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/system/UiAccessClient.h"
#include "os/window/ShellHooks.h"

namespace liteshell::os {

namespace {

inline constexpr DWORD kTrayNotifySignature = 0x34753423u;
inline constexpr uint64_t kIconUpdateThrottleMs = 33; // ~30 FPS cap for high-frequency animated tray icons
inline constexpr uint64_t kTraySnapshotReconcileWindowMs = 30000u;
inline constexpr size_t kMaxTrayIconsPerProcess = 64;
inline constexpr size_t kMaxTotalTrayIcons = 512;
inline constexpr int32_t kMaxSourceIconDimension = 1024;
inline constexpr int32_t kMinDecodedTrayIconDimension = 16;
inline constexpr int32_t kMaxDecodedTrayIconDimension = 64;

HWINEVENTHOOK g_popup_fg_hook = nullptr;
DWORD g_pending_popup_fg_pid = 0;
HWND g_pending_popup_fg_callback_hwnd = nullptr;
uint64_t g_pending_popup_fg_deadline_ms = 0;
HWND g_tray_shell_hwnd = nullptr;

void DisarmPendingPopupForegroundHook() noexcept {
    if (g_popup_fg_hook != nullptr) {
        ::UnhookWinEvent(g_popup_fg_hook);
        g_popup_fg_hook = nullptr;
    }
    g_pending_popup_fg_pid = 0;
    g_pending_popup_fg_callback_hwnd = nullptr;
    g_pending_popup_fg_deadline_ms = 0;
}

[[nodiscard]] std::wstring QueryTrayOwnerProcessImagePath(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return {};
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return {};
    }
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::wstring out;
    if (::QueryFullProcessImageNameW(proc, 0, buf, &len) != FALSE && len > 0) {
        out.assign(buf, len);
    }
    ::CloseHandle(proc);
    return out;
}

[[nodiscard]] float MitchellNetravaliWeight(float x) noexcept {
    x = std::abs(x);
    constexpr float B = 1.0f / 3.0f;
    constexpr float C = 1.0f / 3.0f;
    if (x < 1.0f) {
        return ((12.0f - 9.0f * B - 6.0f * C) * x * x * x +
                (-18.0f + 12.0f * B + 6.0f * C) * x * x +
                (6.0f - 2.0f * B)) /
               6.0f;
    }
    if (x < 2.0f) {
        return ((-B - 6.0f * C) * x * x * x +
                (6.0f * B + 30.0f * C) * x * x +
                (-12.0f * B - 48.0f * C) * x +
                (8.0f * B + 24.0f * C)) /
               6.0f;
    }
    return 0.0f;
}

[[nodiscard]] std::vector<uint8_t> ResamplePremultipliedBgra(
    const std::vector<uint8_t>& src,
    int32_t src_w,
    int32_t src_h,
    int32_t dst_w,
    int32_t dst_h) {
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return {};
    }
    if (src_w == dst_w && src_h == dst_h) {
        return src;
    }

    std::vector<uint8_t> dst(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u, 0);
    const bool downscaling = (dst_w < src_w || dst_h < src_h);

    if (downscaling) {
        // Box-area integration in premultiplied BGRA space for crisp high-DPI downsampling
        const float scale_x = static_cast<float>(src_w) / static_cast<float>(dst_w);
        const float scale_y = static_cast<float>(src_h) / static_cast<float>(dst_h);

        for (int32_t dy = 0; dy < dst_h; ++dy) {
            const float sy0 = static_cast<float>(dy) * scale_y;
            const float sy1 = static_cast<float>(dy + 1) * scale_y;
            const int32_t iy0 = std::clamp(static_cast<int32_t>(std::floor(sy0)), 0, src_h - 1);
            const int32_t iy1 = std::clamp(static_cast<int32_t>(std::ceil(sy1)) - 1, 0, src_h - 1);

            for (int32_t dx = 0; dx < dst_w; ++dx) {
                const float sx0 = static_cast<float>(dx) * scale_x;
                const float sx1 = static_cast<float>(dx + 1) * scale_x;
                const int32_t ix0 = std::clamp(static_cast<int32_t>(std::floor(sx0)), 0, src_w - 1);
                const int32_t ix1 = std::clamp(static_cast<int32_t>(std::ceil(sx1)) - 1, 0, src_w - 1);

                float sum_b = 0.0f;
                float sum_g = 0.0f;
                float sum_r = 0.0f;
                float sum_a = 0.0f;
                float sum_w = 0.0f;

                for (int32_t sy = iy0; sy <= iy1; ++sy) {
                    const float wy =
                        (std::min)(sy1, static_cast<float>(sy + 1)) -
                        (std::max)(sy0, static_cast<float>(sy));
                    if (wy <= 0.0f) continue;

                    for (int32_t sx = ix0; sx <= ix1; ++sx) {
                        const float wx =
                            (std::min)(sx1, static_cast<float>(sx + 1)) -
                            (std::max)(sx0, static_cast<float>(sx));
                        if (wx <= 0.0f) continue;

                        const float w = wx * wy;
                        const size_t idx =
                            (static_cast<size_t>(sy) * static_cast<size_t>(src_w) +
                             static_cast<size_t>(sx)) *
                            4u;
                        sum_b += static_cast<float>(src[idx + 0]) * w;
                        sum_g += static_cast<float>(src[idx + 1]) * w;
                        sum_r += static_cast<float>(src[idx + 2]) * w;
                        sum_a += static_cast<float>(src[idx + 3]) * w;
                        sum_w += w;
                    }
                }

                const size_t out_idx =
                    (static_cast<size_t>(dy) * static_cast<size_t>(dst_w) +
                     static_cast<size_t>(dx)) *
                    4u;
                if (sum_w > 1e-5f) {
                    const uint8_t a = static_cast<uint8_t>(
                        std::clamp(std::lround(sum_a / sum_w), 0L, 255L));
                    const long max_c = static_cast<long>(a);
                    dst[out_idx + 0] = static_cast<uint8_t>(
                        std::clamp(std::lround(sum_b / sum_w), 0L, max_c));
                    dst[out_idx + 1] = static_cast<uint8_t>(
                        std::clamp(std::lround(sum_g / sum_w), 0L, max_c));
                    dst[out_idx + 2] = static_cast<uint8_t>(
                        std::clamp(std::lround(sum_r / sum_w), 0L, max_c));
                    dst[out_idx + 3] = a;
                }
            }
        }
        return dst;
    }

    // Upscaling (e.g. 16x16 or 24x24 -> 32x32): Mitchell-Netravali bicubic in premultiplied BGRA
    const float scale_x = static_cast<float>(src_w) / static_cast<float>(dst_w);
    const float scale_y = static_cast<float>(src_h) / static_cast<float>(dst_h);

    for (int32_t dy = 0; dy < dst_h; ++dy) {
        const float fy = (static_cast<float>(dy) + 0.5f) * scale_y - 0.5f;
        const int32_t cy = static_cast<int32_t>(std::floor(fy));

        for (int32_t dx = 0; dx < dst_w; ++dx) {
            const float fx = (static_cast<float>(dx) + 0.5f) * scale_x - 0.5f;
            const int32_t cx = static_cast<int32_t>(std::floor(fx));

            float sum_b = 0.0f;
            float sum_g = 0.0f;
            float sum_r = 0.0f;
            float sum_a = 0.0f;
            float sum_w = 0.0f;

            for (int32_t ky = -1; ky <= 2; ++ky) {
                const int32_t sy = std::clamp(cy + ky, 0, src_h - 1);
                const float wy = MitchellNetravaliWeight(fy - static_cast<float>(cy + ky));
                for (int32_t kx = -1; kx <= 2; ++kx) {
                    const int32_t sx = std::clamp(cx + kx, 0, src_w - 1);
                    const float wx = MitchellNetravaliWeight(fx - static_cast<float>(cx + kx));
                    const float w = wx * wy;
                    const size_t idx =
                        (static_cast<size_t>(sy) * static_cast<size_t>(src_w) +
                         static_cast<size_t>(sx)) *
                        4u;
                    sum_b += static_cast<float>(src[idx + 0]) * w;
                    sum_g += static_cast<float>(src[idx + 1]) * w;
                    sum_r += static_cast<float>(src[idx + 2]) * w;
                    sum_a += static_cast<float>(src[idx + 3]) * w;
                    sum_w += w;
                }
            }

            const size_t out_idx =
                (static_cast<size_t>(dy) * static_cast<size_t>(dst_w) +
                 static_cast<size_t>(dx)) *
                4u;
            if (std::abs(sum_w) > 1e-5f) {
                const uint8_t a = static_cast<uint8_t>(
                    std::clamp(std::lround(sum_a / sum_w), 0L, 255L));
                const long max_c = static_cast<long>(a);
                dst[out_idx + 0] = static_cast<uint8_t>(
                    std::clamp(std::lround(sum_b / sum_w), 0L, max_c));
                dst[out_idx + 1] = static_cast<uint8_t>(
                    std::clamp(std::lround(sum_g / sum_w), 0L, max_c));
                dst[out_idx + 2] = static_cast<uint8_t>(
                    std::clamp(std::lround(sum_r / sum_w), 0L, max_c));
                dst[out_idx + 3] = a;
            }
        }
    }
    return dst;
}

// 32-bit handle wire layout serialized by shell32!Shell_NotifyIconW (dwData = 1)
#pragma pack(push, 1)
struct NotifyIconDataWire32 {
    uint32_t cb_size;
    uint32_t hwnd; // 32-bit HWND zero-extended via UlongToHandle
    uint32_t uid;
    uint32_t flags;
    uint32_t callback_message;
    uint32_t hicon; // 32-bit HICON zero-extended via UlongToHandle
    wchar_t tip[128];
    uint32_t state;
    uint32_t state_mask;
    wchar_t info[256];
    union {
        uint32_t timeout;
        uint32_t version;
    };
    wchar_t info_title[64];
    uint32_t info_flags;
    GUID guid_item;
    uint32_t balloon_icon;
};

struct TrayNotifyPayloadWire32 {
    uint32_t signature; // 0x34753423
    uint32_t message;   // NIM_ADD, NIM_MODIFY, NIM_DELETE, NIM_SETFOCUS, NIM_SETVERSION
    NotifyIconDataWire32 nid;
};

// Native 64-bit NOTIFYICONDATAW fallback wire layout (for direct in-process or custom tests)
struct TrayNotifyPayloadNative64 {
    uint32_t signature;
    uint32_t message;
    NOTIFYICONDATAW nid;
};

// Exact 40-byte wire layout sent by Windows 10/11 shell32!Shell_NotifyIconGetRect (dwData = 3)
struct NotifyIconGetRectWire32 {
    uint32_t signature; // 0x34753423
    uint32_t command;   // 1 = origin (left, top), 2 = dimensions (width, height)
    uint32_t cb_size;   // 0x20 (32)
    uint32_t padding;   // 0
    uint32_t hwnd;      // 32-bit HWND zero-extended
    uint32_t uid;
    GUID guid_item;
};

// Legacy 32-byte synthetic layout fallback for custom unit tests
struct NotifyIconIdLegacyWire32 {
    uint32_t magic;
    uint32_t cb_size;
    uint32_t hwnd;
    uint32_t uid;
    GUID guid_item;
};
#pragma pack(pop)

static_assert(sizeof(NotifyIconDataWire32) == 956, "NotifyIconDataWire32 must be 956 bytes");
static_assert(sizeof(NotifyIconGetRectWire32) == 40, "NotifyIconGetRectWire32 must be 40 bytes");

constexpr size_t kWire32HeaderBytes = offsetof(NotifyIconDataWire32, tip);       // 24
constexpr size_t kWire32V1Bytes = kWire32HeaderBytes + sizeof(wchar_t) * 64;     // 152 (szTip[64])
constexpr size_t kWire32V2Bytes = offsetof(NotifyIconDataWire32, guid_item);     // 936
constexpr size_t kWire32V3Bytes = offsetof(NotifyIconDataWire32, balloon_icon);  // 952

struct NormalizedNotifyData {
    uint32_t message = 0;
    HWND hwnd = nullptr;
    uint32_t uid = 0;
    uint32_t flags = 0;
    uint32_t callback_message = 0;
    HICON hicon = nullptr;
    std::wstring tip;
    uint32_t state = 0;
    uint32_t state_mask = 0;
    std::wstring info;
    std::wstring info_title;
    uint32_t info_flags = 0;
    HICON balloon_icon = nullptr;
    uint32_t version = 0;
    GUID guid{};
};

template <size_t N>
[[nodiscard]] std::wstring CopyBoundedWideString(
    const wchar_t (&buf)[N], size_t max_chars = N) {
    const size_t limit = (std::min)(N, max_chars);
    size_t len = 0;
    while (len < limit && buf[len] != L'\0') {
        ++len;
    }
    return std::wstring(buf, len);
}

[[nodiscard]] bool ParseNotifyPayload(
    const COPYDATASTRUCT* cds, NormalizedNotifyData& out) {
    if (cds == nullptr || cds->lpData == nullptr || cds->cbData < 8 + kWire32HeaderBytes) {
        return false;
    }

    uint32_t header_words[3]{};
    std::memcpy(header_words, cds->lpData, sizeof(header_words));
    const uint32_t sig = header_words[0];
    if (sig != kTrayNotifySignature && sig != 0) {
        return false;
    }

    const uint32_t nim_msg = header_words[1];
    const uint32_t nid_cb_size = header_words[2];

    constexpr uint32_t kNative64V1Size =
        static_cast<uint32_t>(offsetof(NOTIFYICONDATAW, szTip) + sizeof(wchar_t) * 64);
    constexpr uint32_t kNative64V2Size =
        static_cast<uint32_t>(offsetof(NOTIFYICONDATAW, guidItem));
    constexpr uint32_t kNative64V3Size =
        static_cast<uint32_t>(offsetof(NOTIFYICONDATAW, hBalloonIcon));

    // Check if the sender passed native 64-bit NOTIFYICONDATAW (V1/V2/V3/Vista+) in a test
    const bool is_native64_size =
        nid_cb_size == sizeof(NOTIFYICONDATAW) ||
        nid_cb_size == kNative64V3Size ||
        nid_cb_size == kNative64V2Size ||
        nid_cb_size == kNative64V1Size;
    if (is_native64_size && cds->cbData >= 8u + static_cast<size_t>(nid_cb_size)) {
        TrayNotifyPayloadNative64 native_pkt{};
        const size_t copy_native =
            (std::min)(static_cast<size_t>(8u + nid_cb_size), sizeof(TrayNotifyPayloadNative64));
        std::memcpy(&native_pkt, cds->lpData, copy_native);
        const HWND candidate_hwnd = native_pkt.nid.hWnd;
        const bool native_hwnd_valid =
            (candidate_hwnd != nullptr && ::IsWindow(candidate_hwnd));
        // kNative64V2Size and kWire32V3Bytes are both 952 bytes; avoid misparsing a 32-bit wire
        // packet (whose uid=0, flags=0 overlays native64 hWnd as nullptr) when wire32 hwnd is valid.
        bool wire32_hwnd_valid = false;
        if (!native_hwnd_valid && cds->cbData >= 16u) {
            uint32_t wire32_hwnd_raw = 0;
            std::memcpy(
                &wire32_hwnd_raw,
                static_cast<const uint8_t*>(cds->lpData) + 12,
                sizeof(wire32_hwnd_raw));
            const HWND wire32_hwnd = static_cast<HWND>(UlongToHandle(wire32_hwnd_raw));
            wire32_hwnd_valid = (wire32_hwnd != nullptr && ::IsWindow(wire32_hwnd));
        }
        if (native_hwnd_valid || (candidate_hwnd == nullptr && !wire32_hwnd_valid)) {
            const bool is_v1 = (nid_cb_size <= kNative64V1Size);
            const bool has_guid = (nid_cb_size >= kNative64V3Size);
            uint32_t valid_mask = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            if (!is_v1) {
                valid_mask |= (NIF_STATE | NIF_INFO);
            }
            if (has_guid) {
                valid_mask |= NIF_GUID;
            }

            out.message = nim_msg;
            out.hwnd = candidate_hwnd;
            out.uid = native_pkt.nid.uID;
            out.flags = native_pkt.nid.uFlags & valid_mask;
            out.callback_message = native_pkt.nid.uCallbackMessage;
            out.hicon = native_pkt.nid.hIcon;
            out.tip = CopyBoundedWideString(native_pkt.nid.szTip, is_v1 ? 64u : 128u);
            if (!is_v1) {
                out.state = native_pkt.nid.dwState;
                out.state_mask = native_pkt.nid.dwStateMask;
                out.info = CopyBoundedWideString(native_pkt.nid.szInfo);
                out.info_title = CopyBoundedWideString(native_pkt.nid.szInfoTitle);
                out.info_flags = native_pkt.nid.dwInfoFlags;
                out.version = native_pkt.nid.uVersion;
            }
            if (has_guid) {
                out.guid = native_pkt.nid.guidItem;
            }
            if (nid_cb_size >= sizeof(NOTIFYICONDATAW)) {
                out.balloon_icon = native_pkt.nid.hBalloonIcon;
            }
            return true;
        }
    }

    // Standard Windows shell32.dll 32-bit handle zero-extended wire format
    const size_t payload_avail = static_cast<size_t>(cds->cbData) - 8u;
    const size_t declared_bytes =
        (nid_cb_size >= kWire32HeaderBytes)
            ? static_cast<size_t>(nid_cb_size)
            : sizeof(NotifyIconDataWire32);
    const size_t copy_bytes =
        (std::min)({payload_avail, declared_bytes, sizeof(NotifyIconDataWire32)});
    if (copy_bytes < kWire32HeaderBytes) {
        return false;
    }

    NotifyIconDataWire32 wire{};
    std::memcpy(&wire, static_cast<const uint8_t*>(cds->lpData) + 8, copy_bytes);

    const bool is_v1 = (copy_bytes <= kWire32V1Bytes);
    const bool has_v2 = (copy_bytes >= kWire32V2Bytes);
    const bool has_v3_guid = (copy_bytes >= kWire32V3Bytes);

    uint32_t valid_mask = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    if (has_v2) {
        valid_mask |= (NIF_STATE | NIF_INFO);
    }
    if (has_v3_guid) {
        valid_mask |= NIF_GUID;
    }

    out.message = nim_msg;
    out.hwnd = static_cast<HWND>(UlongToHandle(wire.hwnd));
    out.uid = wire.uid;
    out.flags = wire.flags & valid_mask;
    out.callback_message = wire.callback_message;
    out.hicon = static_cast<HICON>(UlongToHandle(wire.hicon));
    out.tip = CopyBoundedWideString(wire.tip, is_v1 ? 64u : 128u);
    if (has_v2) {
        out.state = wire.state;
        out.state_mask = wire.state_mask;
        out.info = CopyBoundedWideString(wire.info);
        out.info_title = CopyBoundedWideString(wire.info_title);
        out.info_flags = wire.info_flags;
        out.version = wire.version;
    } else if (nim_msg == NIM_SETVERSION &&
               copy_bytes >= offsetof(NotifyIconDataWire32, version) + sizeof(uint32_t)) {
        out.version = wire.version;
    }
    if (has_v3_guid) {
        out.guid = wire.guid_item;
    }
    if (copy_bytes >= sizeof(NotifyIconDataWire32)) {
        out.balloon_icon = static_cast<HICON>(UlongToHandle(wire.balloon_icon));
    }
    return true;
}

LRESULT CALLBACK TrayNotifyAnchorWndProc(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    if (msg == WM_NCHITTEST) {
        // WS_EX_TRANSPARENT alone does NOT make a WS_CHILD window mouse-transparent;
        // returning HTTRANSPARENT passes hit-testing directly to parent Shell_TrayWnd.
        return HTTRANSPARENT;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

} // namespace

TrayProtocolParser::~TrayProtocolParser() noexcept {
    Shutdown();
}

bool TrayProtocolParser::InitializeAnchorChildWindow(
    HWND parent_tray_hwnd, const RectI& initial_bounds, bool preserve_entries) {
    DisarmPendingPopupForegroundHook();
    if (tray_notify_hwnd_ != nullptr) {
        if (::IsWindow(tray_notify_hwnd_)) {
            ::DestroyWindow(tray_notify_hwnd_);
        }
        tray_notify_hwnd_ = nullptr;
    }
    if (g_tray_shell_hwnd == parent_tray_hwnd_) {
        g_tray_shell_hwnd = nullptr;
    }
    parent_tray_hwnd_ = nullptr;
    if (!preserve_entries) {
        entries_.clear();
    }

    if (parent_tray_hwnd == nullptr || !::IsWindow(parent_tray_hwnd)) {
        return false;
    }

    parent_tray_hwnd_ = parent_tray_hwnd;
    g_tray_shell_hwnd = parent_tray_hwnd;
    HINSTANCE hinst = ::GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    if (!::GetClassInfoExW(hinst, kTrayNotifyWindowClass, &wc)) {
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.style = 0;
        wc.lpfnWndProc = &TrayNotifyAnchorWndProc;
        wc.hInstance = hinst;
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kTrayNotifyWindowClass;
        if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    }

    tray_notify_hwnd_ = ::CreateWindowExW(
        WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        kTrayNotifyWindowClass,
        L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        initial_bounds.left,
        initial_bounds.top,
        (std::max)(1, initial_bounds.Width()),
        (std::max)(1, initial_bounds.Height()),
        parent_tray_hwnd_,
        nullptr,
        hinst,
        nullptr);

    if (tray_notify_hwnd_ != nullptr) {
        ::SetWindowLongPtrW(
            tray_notify_hwnd_,
            GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(&TrayNotifyAnchorWndProc));
    }

    return tray_notify_hwnd_ != nullptr;
}

void TrayProtocolParser::Shutdown() noexcept {
    DisarmPendingPopupForegroundHook();
    if (tray_notify_hwnd_ != nullptr) {
        if (::IsWindow(tray_notify_hwnd_)) {
            ::DestroyWindow(tray_notify_hwnd_);
        }
        tray_notify_hwnd_ = nullptr;
    }
    if (g_tray_shell_hwnd == parent_tray_hwnd_) {
        g_tray_shell_hwnd = nullptr;
    }
    parent_tray_hwnd_ = nullptr;
    entries_.clear();
}

void TrayProtocolParser::UpdateAnchorBounds(const RectI& bounds_in_parent) noexcept {
    if (tray_notify_hwnd_ != nullptr && ::IsWindow(tray_notify_hwnd_)) {
        ::SetWindowPos(
            tray_notify_hwnd_,
            HWND_BOTTOM,
            bounds_in_parent.left,
            bounds_in_parent.top,
            (std::max)(1, bounds_in_parent.Width()),
            (std::max)(1, bounds_in_parent.Height()),
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

void TrayProtocolParser::SetTrayChangedCallback(TrayChangedCallback callback) {
    changed_callback_ = std::move(callback);
}

void TrayProtocolParser::SetTrayBalloonCallback(TrayBalloonCallback callback) {
    balloon_callback_ = std::move(callback);
}

void TrayProtocolParser::SetIconRectQueryCallback(IconRectQueryCallback callback) {
    rect_query_callback_ = std::move(callback);
}

std::optional<LRESULT> TrayProtocolParser::HandleCopyData(
    HWND /*receiver_hwnd*/, WPARAM /*wparam*/, const COPYDATASTRUCT* cds) {
    if (cds == nullptr) {
        return std::nullopt;
    }

    if (cds->dwData == 1) {
        return HandleNotifyIconCommand(cds);
    }
    if (cds->dwData == 3) {
        return HandleNotifyIconGetRect(cds);
    }
    return std::nullopt;
}

LRESULT TrayProtocolParser::HandleNotifyIconCommand(const COPYDATASTRUCT* cds) {
    NormalizedNotifyData data{};
    if (!ParseNotifyPayload(cds, data)) {
        return FALSE;
    }

    const TrayItemKey key =
        TrayItemKey::FromFields(data.flags, data.guid, data.hwnd, data.uid);
    const uint64_t now_ms = ::GetTickCount64();

    switch (data.message) {
        case NIM_ADD:
        case NIM_MODIFY: {
            TrayIconEntry* existing = FindEntryMutable(key, /*allow_hwnd_uid_fallback=*/true);
            const bool is_new = (existing == nullptr);

            if (is_new) {
                if (data.message == NIM_MODIFY) {
                    return FALSE;
                }
                if (data.hwnd == nullptr || !::IsWindow(data.hwnd)) {
                    return FALSE;
                }
                DWORD owner_pid = 0;
                ::GetWindowThreadProcessId(data.hwnd, &owner_pid);

                // If this process had entry(ies) restored from a polite-restart snapshot and
                // now sends a brand-new NIM_ADD after TaskbarCreated (e.g., allocating a fresh
                // incremented uID, new HWND, or new GUID without sending NIM_DELETE for the old
                // one, as Intel Graphics Software does via nextSysTrayId_), evict its unconfirmed
                // snapshot entry(ies) so it never duplicates in the tray, and preserve its slot
                // index so restart never shuffles tray icon order.
                std::optional<size_t> replace_index;
                if (owner_pid != 0) {
                    std::vector<TrayIconEntry> evicted_snapshot_entries;
                    for (auto it = entries_.begin(); it != entries_.end();) {
                        if (!it->restored_from_snapshot) {
                            ++it;
                            continue;
                        }
                        if (now_ms >= it->last_update_tick_ms &&
                            (now_ms - it->last_update_tick_ms) > kTraySnapshotReconcileWindowMs) {
                            it->restored_from_snapshot = false;
                            ++it;
                            continue;
                        }
                        DWORD entry_pid = it->snapshot_owner_pid;
                        if (entry_pid == 0 && it->hwnd != nullptr && ::IsWindow(it->hwnd)) {
                            ::GetWindowThreadProcessId(it->hwnd, &entry_pid);
                        }
                        if (entry_pid == owner_pid) {
                            if (!replace_index.has_value()) {
                                replace_index = static_cast<size_t>(it - entries_.begin());
                            }
                            evicted_snapshot_entries.push_back(std::move(*it));
                            it = entries_.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    if (changed_callback_) {
                        for (const auto& evicted : evicted_snapshot_entries) {
                            changed_callback_(TrayChangeType::Deleted, evicted);
                        }
                    }
                }

                if (entries_.size() >= kMaxTotalTrayIcons ||
                    (owner_pid != 0 && CountIconsForProcess(owner_pid) >= kMaxTrayIconsPerProcess)) {
                    ReapZombieIcons();
                    if (entries_.size() >= kMaxTotalTrayIcons ||
                        (owner_pid != 0 &&
                         CountIconsForProcess(owner_pid) >= kMaxTrayIconsPerProcess)) {
                        return FALSE;
                    }
                }

                TrayIconEntry fresh{};
                fresh.key = key;
                fresh.hwnd = data.hwnd;
                fresh.uid = data.uid;
                fresh.guid = data.guid;
                fresh.has_guid = key.use_guid;
                if (replace_index.has_value() && *replace_index <= entries_.size()) {
                    auto inserted = entries_.insert(
                        entries_.begin() + static_cast<ptrdiff_t>(*replace_index),
                        std::move(fresh));
                    existing = &(*inserted);
                } else {
                    entries_.push_back(std::move(fresh));
                    existing = &entries_.back();
                }
            } else {
                existing->restored_from_snapshot = false;
            }

            if (data.hwnd != nullptr) {
                existing->hwnd = data.hwnd;
                existing->key.hwnd = data.hwnd;
                if (existing->exe_path.empty()) {
                    existing->exe_path = QueryTrayOwnerProcessImagePath(data.hwnd);
                }
            }
            existing->uid = data.uid;
            existing->key.uid = data.uid;

            if ((data.flags & NIF_MESSAGE) != 0) {
                existing->callback_message = data.callback_message;
            }
            if ((data.flags & NIF_TIP) != 0) {
                existing->tooltip = data.tip;
            }
            if ((data.flags & NIF_STATE) != 0) {
                existing->state =
                    (existing->state & ~data.state_mask) | (data.state & data.state_mask);
            }
            if ((data.flags & NIF_GUID) != 0 && TrayItemKey::IsNonZeroGuid(data.guid)) {
                existing->guid = data.guid;
                existing->has_guid = true;
                existing->key.use_guid = true;
                existing->key.guid = data.guid;
            }

            // Synchronous pixel extraction of HICON before WM_COPYDATA returns.
            // No permanent GDI HICON copy is retained after BGRA pixels are extracted.
            bool icon_changed = false;
            if ((data.flags & NIF_ICON) != 0 && data.hicon != nullptr) {
                DecodedIconBitmap decoded = ExtractIconBgraPixels(data.hicon);
                if (decoded.IsValid()) {
                    if (decoded.pixel_hash != existing->icon_bitmap.pixel_hash ||
                        !existing->icon_bitmap.IsValid()) {
                        existing->icon_bitmap = std::move(decoded);
                        icon_changed = true;
                    }
                }
            }

            // Legacy balloon notifications (NIF_INFO)
            if ((data.flags & NIF_INFO) != 0 && (!data.info.empty() || !data.info_title.empty())) {
                if (balloon_callback_) {
                    TrayBalloonNotification balloon{};
                    balloon.key = existing->key;
                    balloon.owner_hwnd = existing->hwnd;
                    balloon.uid = existing->uid;
                    balloon.callback_message = existing->callback_message;
                    balloon.version = existing->version;
                    balloon.info_flags = data.info_flags;
                    balloon.title = data.info_title;
                    balloon.body = data.info;

                    // Derive app name from tooltip's first line or executable stem
                    if (!existing->tooltip.empty()) {
                        const size_t nl = existing->tooltip.find_first_of(L"\r\n");
                        balloon.app_name = (nl == std::wstring::npos)
                            ? existing->tooltip
                            : existing->tooltip.substr(0, nl);
                    }
                    std::wstring exe_stem;
                    if (!existing->exe_path.empty()) {
                        const size_t slash = existing->exe_path.find_last_of(L"\\/");
                        std::wstring fname = (slash == std::wstring::npos)
                            ? existing->exe_path
                            : existing->exe_path.substr(slash + 1);
                        const size_t dot = fname.rfind(L'.');
                        exe_stem = (dot == std::wstring::npos) ? fname : fname.substr(0, dot);
                        balloon.app_id = fname;
                    }
                    if (balloon.app_name.empty()) {
                        balloon.app_name = exe_stem;
                    }
                    if (balloon.app_id.empty()) {
                        balloon.app_id = balloon.app_name;
                    }

                    if ((data.info_flags & NIIF_ICON_MASK) == NIIF_USER &&
                        data.balloon_icon != nullptr) {
                        DecodedIconBitmap custom_bmp = ExtractIconBgraPixels(data.balloon_icon);
                        if (custom_bmp.IsValid()) {
                            balloon.icon_bitmap = std::move(custom_bmp);
                        }
                    }
                    if (!balloon.icon_bitmap.IsValid() && existing->icon_bitmap.IsValid()) {
                        balloon.icon_bitmap = existing->icon_bitmap;
                    }

                    balloon_callback_(balloon);
                } else {
                    AcknowledgeSilentBalloonNotification(*existing);
                }
            }

            const bool should_notify =
                is_new || icon_changed ||
                (now_ms - existing->last_update_tick_ms >= kIconUpdateThrottleMs);
            existing->last_update_tick_ms = now_ms;

            if (should_notify && changed_callback_) {
                changed_callback_(
                    is_new ? TrayChangeType::Added : TrayChangeType::Modified, *existing);
            }
            return TRUE;
        }

        case NIM_DELETE: {
            TrayIconEntry* target = FindEntryMutable(key, true);
            if (target != nullptr) {
                const ptrdiff_t idx = target - entries_.data();
                TrayIconEntry removed = std::move(*target);
                entries_.erase(entries_.begin() + idx);
                if (changed_callback_) {
                    changed_callback_(TrayChangeType::Deleted, removed);
                }
                return TRUE;
            }
            return FALSE;
        }

        case NIM_SETFOCUS:
            return TRUE;

        case NIM_SETVERSION: {
            if (TrayIconEntry* existing = FindEntryMutable(key, true)) {
                existing->restored_from_snapshot = false;
                existing->version = data.version;
                if (changed_callback_) {
                    changed_callback_(TrayChangeType::VersionChanged, *existing);
                }
                return TRUE;
            }
            return FALSE;
        }

        default:
            return FALSE;
    }
}

LRESULT TrayProtocolParser::HandleNotifyIconGetRect(
    const COPYDATASTRUCT* cds) const noexcept {
    if (cds == nullptr || cds->lpData == nullptr) {
        return 0;
    }

    uint32_t query_cmd = 1; // 1 = origin (left, top), 2 = size (width, height)
    HWND req_hwnd = nullptr;
    uint32_t req_uid = 0;
    GUID req_guid{};

    if (cds->cbData >= sizeof(NotifyIconGetRectWire32)) {
        NotifyIconGetRectWire32 req{};
        std::memcpy(&req, cds->lpData, sizeof(req));
        if (req.signature != kTrayNotifySignature && req.signature != 0) {
            return 0;
        }
        query_cmd = req.command;
        req_hwnd = static_cast<HWND>(UlongToHandle(req.hwnd));
        req_uid = req.uid;
        req_guid = req.guid_item;
    } else if (cds->cbData >= sizeof(NotifyIconIdLegacyWire32)) {
        NotifyIconIdLegacyWire32 legacy{};
        std::memcpy(&legacy, cds->lpData, sizeof(legacy));
        query_cmd = (legacy.magic == 2u) ? 2u : 1u;
        req_hwnd = static_cast<HWND>(UlongToHandle(legacy.hwnd));
        req_uid = legacy.uid;
        req_guid = legacy.guid_item;
    } else {
        return 0;
    }

    const uint32_t flags = TrayItemKey::IsNonZeroGuid(req_guid) ? NIF_GUID : 0u;
    const TrayItemKey key =
        TrayItemKey::FromFields(flags, req_guid, req_hwnd, req_uid);

    const TrayIconEntry* entry = FindEntryWithFallback(key, true);
    if (entry == nullptr) {
        return 0;
    }

    RectI target_rect = chevron_screen_rect_;
    if (rect_query_callback_) {
        const RectI queried = rect_query_callback_(*entry);
        if (!queried.IsEmpty()) {
            target_rect = queried;
        }
    }

    if (query_cmd == 2u) {
        // Call 1 from shell32!Shell_NotifyIconGetRect: LOWORD = width, HIWORD = height
        const int32_t w = std::clamp(target_rect.Width(), 1, 32767);
        const int32_t h = std::clamp(target_rect.Height(), 1, 32767);
        return MAKELRESULT(static_cast<WORD>(w), static_cast<WORD>(h));
    }

    // Call 2 from shell32!Shell_NotifyIconGetRect: LOWORD = left, HIWORD = top
    return MAKELRESULT(
        static_cast<WORD>(static_cast<int16_t>(target_rect.left)),
        static_cast<WORD>(static_cast<int16_t>(target_rect.top)));
}

namespace {

[[nodiscard]] bool IsThreadInWin32MenuMode(DWORD tid) noexcept {
    if (tid == 0) {
        return false;
    }
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (::GetGUIThreadInfo(tid, &gti)) {
        if ((gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) != 0 ||
            gti.hwndMenuOwner != nullptr) {
            return true;
        }
    }
    return false;
}

struct TrayPopupSearchCtx {
    DWORD target_pid = 0;
    HWND callback_hwnd = nullptr;
    bool found_popup = false;
};

BOOL CALLBACK EnumTrayTargetPopupProc(HWND hwnd, LPARAM lparam) noexcept {
    auto* ctx = reinterpret_cast<TrayPopupSearchCtx*>(lparam);
    if (!ctx || !::IsWindowVisible(hwnd)) {
        return TRUE;
    }

    wchar_t cls_buf[64]{};
    if (::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf))) > 0 &&
        std::wcscmp(cls_buf, L"#32768") == 0) {
        ctx->found_popup = true;
        return FALSE;
    }

    if (hwnd == ctx->callback_hwnd) {
        return TRUE;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid != ctx->target_pid) {
        return TRUE;
    }

    if (ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
        return TRUE;
    }

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (style & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0 ||
        (ex_style & (WS_EX_APPWINDOW | WS_EX_TRANSPARENT | WS_EX_DLGMODALFRAME)) != 0) {
        return TRUE;
    }
    const bool is_tool_window = (ex_style & WS_EX_TOOLWINDOW) != 0;
    if (!is_tool_window && (style & WS_CAPTION) == WS_CAPTION) {
        return TRUE;
    }
    if ((style & WS_POPUP) != 0 || (ex_style & (WS_EX_TOOLWINDOW | WS_EX_TOPMOST)) != 0) {
        DWORD cloaked = 0;
        if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
            cloaked != 0) {
            return TRUE;
        }
        RECT rc{};
        if (::GetWindowRect(hwnd, &rc) &&
            (rc.right - rc.left) > 4 &&
            (rc.bottom - rc.top) > 4 &&
            ::MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) != nullptr) {
            ctx->found_popup = true;
            return FALSE;
        }
    }
    return TRUE;
}

[[nodiscard]] bool IsTargetProcessPopupOrMenuActive(
    HWND callback_hwnd, DWORD target_pid, DWORD target_tid) noexcept {
    if (HWND menu_hwnd = ::FindWindowW(L"#32768", nullptr);
        menu_hwnd != nullptr && ::IsWindowVisible(menu_hwnd)) {
        return true;
    }
    if (IsThreadInWin32MenuMode(target_tid)) {
        return true;
    }
    if (const HWND fg_hwnd = ::GetForegroundWindow(); fg_hwnd != nullptr) {
        if (IsThreadInWin32MenuMode(::GetWindowThreadProcessId(fg_hwnd, nullptr))) {
            return true;
        }
    }
    if (target_pid != 0) {
        TrayPopupSearchCtx search_ctx{target_pid, callback_hwnd, false};
        ::EnumWindows(&EnumTrayTargetPopupProc, reinterpret_cast<LPARAM>(&search_ctx));
        if (search_ctx.found_popup) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsMessageOnlyOrUnactivatableWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return true;
    }
    const HWND parent = ::GetAncestor(hwnd, GA_PARENT);
    if (parent == HWND_MESSAGE) {
        return true;
    }
    // Message-only windows have the hidden system "Message" window (not GetDesktopWindow()) as parent.
    const HWND desktop = ::GetDesktopWindow();
    if (parent != nullptr && desktop != nullptr && parent != desktop) {
        return true;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    return (style & (WS_CHILD | WS_DISABLED)) != 0;
}

// Returns true when hwnd is a visible normal application window (not a hidden or 0x0/1x1
// message helper). Native Explorer never calls SetForegroundWindow() on such a window
// before dispatching tray callbacks, avoiding pulling background main windows to the front
// on right-click.
[[nodiscard]] bool IsVisibleNormalAppWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return false;
    }
    if (ShellHooks::IsEligibleTaskbarWindow(hwnd)) {
        return true;
    }
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_TOOLWINDOW) != 0) {
        return false;
    }
    RECT rc{};
    return ::GetWindowRect(hwnd, &rc) &&
           (rc.right - rc.left) > 4 &&
           (rc.bottom - rc.top) > 4;
}

[[nodiscard]] bool IsWindowThreadResponsiveForAttach(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || ::IsHungAppWindow(hwnd)) {
        return false;
    }
    DWORD_PTR probe_res = 0;
    return ::SendMessageTimeoutW(
               hwnd,
               WM_NULL,
               0,
               0,
               SMTO_ABORTIFHUNG | SMTO_BLOCK,
               30,
               &probe_res) != 0;
}

[[nodiscard]] HWND ResolveOwnShellTrayHwnd() noexcept {
    const DWORD self_pid = ::GetCurrentProcessId();
    auto is_own_window = [self_pid](HWND hwnd) noexcept -> bool {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            return false;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(hwnd, &pid);
        return pid == self_pid;
    };
    if (is_own_window(g_tray_shell_hwnd)) {
        return g_tray_shell_hwnd;
    }
    const HWND found = ::FindWindowW(kSystemTrayWindowClass, nullptr);
    return is_own_window(found) ? found : nullptr;
}

void PulseForegroundMaskKey() noexcept {
    (void)uiaccess::PulseMaskKeyWithFallback();
}

void PostSetCursorRecovery(HWND hwnd) noexcept {
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        (void)::PostMessageW(
            hwnd,
            WM_SETCURSOR,
            reinterpret_cast<WPARAM>(hwnd),
            MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
}

[[nodiscard]] bool IsSelfForeground() noexcept {
    const HWND fg = ::GetForegroundWindow();
    if (fg == nullptr) {
        return false;
    }
    DWORD pid = 0;
    (void)::GetWindowThreadProcessId(fg, &pid);
    return pid == ::GetCurrentProcessId();
}

// Temporarily promotes LiteShell's Shell_TrayWnd to foreground so AllowSetForegroundWindow()
// succeeds legally before dispatching WM_CONTEXTMENU to an HWND_MESSAGE tray app (e.g. WPF/DSATray).
bool AcquireForegroundForShellTray(HWND fg_hwnd, DWORD fg_tid) noexcept {
    const HWND tray_hwnd = ResolveOwnShellTrayHwnd();
    if (tray_hwnd == nullptr) {
        return false;
    }
    if (::SetForegroundWindow(tray_hwnd) && IsSelfForeground()) {
        return true;
    }
    // Prefer unassigned mask-key pulse over AttachThreadInput so foreign app input queues
    // (PQ) are not detached/reallocated and Z-order/activation state stays intact.
    PulseForegroundMaskKey();
    if (::SetForegroundWindow(tray_hwnd) && IsSelfForeground()) {
        return true;
    }
    const DWORD cur_tid = ::GetCurrentThreadId();
    bool attached_fg = false;
    if (fg_tid != 0 && fg_tid != cur_tid && IsWindowThreadResponsiveForAttach(fg_hwnd)) {
        attached_fg = (::AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE);
    }
    (void)::SetForegroundWindow(tray_hwnd);
    if (attached_fg) {
        (void)::AttachThreadInput(cur_tid, fg_tid, FALSE);
        PostSetCursorRecovery(fg_hwnd);
    }
    if (!IsSelfForeground()) {
        (void)uiaccess::ActivateWindowViaHelper(tray_hwnd);
    }
    return IsSelfForeground();
}

void ForceSetForegroundPopupWindow(HWND popup_hwnd) noexcept {
    if (popup_hwnd == nullptr || !::IsWindow(popup_hwnd)) {
        return;
    }
    const HWND fg_hwnd = ::GetForegroundWindow();
    if (fg_hwnd == popup_hwnd) {
        return;
    }
    DWORD fg_pid = 0;
    const DWORD fg_tid =
        (fg_hwnd != nullptr) ? ::GetWindowThreadProcessId(fg_hwnd, &fg_pid) : 0;
    // Cross-thread SetForegroundWindow posts QEVENT_ACTIVATE asynchronously, so
    // GetForegroundWindow() does not update synchronously on return; trust a TRUE return
    // from Win32k when we already hold foreground or after the mask-key pulse.
    if ((fg_hwnd == nullptr || fg_pid == ::GetCurrentProcessId()) &&
        ::SetForegroundWindow(popup_hwnd) != FALSE) {
        return;
    }

    PulseForegroundMaskKey();
    if (::SetForegroundWindow(popup_hwnd) != FALSE) {
        return;
    }

    // Only attach to the current foreground thread (never popup_tid!) so we don't reset
    // the popup thread's Mouse.Capture / menu state (which would flash-close WPF ContextMenu).
    const DWORD cur_tid = ::GetCurrentThreadId();
    bool attached_fg = false;
    if (fg_tid != 0 && fg_tid != cur_tid && IsWindowThreadResponsiveForAttach(fg_hwnd)) {
        attached_fg = (::AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE);
    }

    const BOOL fg_ok = ::SetForegroundWindow(popup_hwnd);

    if (attached_fg) {
        (void)::AttachThreadInput(cur_tid, fg_tid, FALSE);
        PostSetCursorRecovery(fg_hwnd);
    }
    if (!fg_ok) {
        (void)uiaccess::ActivateWindowViaHelper(popup_hwnd);
    }
}

void CALLBACK TrayPopupShowWinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG id_object,
    LONG id_child,
    DWORD /*id_event_thread*/,
    DWORD /*time_ms*/) noexcept {
    if (event != EVENT_OBJECT_SHOW || id_object != OBJID_WINDOW ||
        id_child != CHILDID_SELF || hwnd == nullptr || g_pending_popup_fg_pid == 0) {
        return;
    }
    if (::GetTickCount64() > g_pending_popup_fg_deadline_ms) {
        DisarmPendingPopupForegroundHook();
        return;
    }
    if (hwnd == g_pending_popup_fg_callback_hwnd || !::IsWindowVisible(hwnd) ||
        ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
        return;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid != g_pending_popup_fg_pid) {
        return;
    }

    wchar_t cls_buf[64]{};
    if (::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf))) > 0) {
        // Native Win32 #32768 menus manage kernel menu mode themselves; skip shadow/tooltip helpers.
        if (std::wcscmp(cls_buf, L"#32768") == 0 ||
            std::wcscmp(cls_buf, L"SysShadow") == 0 ||
            std::wcscmp(cls_buf, L"tooltips_class32") == 0) {
            return;
        }
    }

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) != 0 ||
        (style & WS_CAPTION) == WS_CAPTION ||
        (style & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0 ||
        (ex_style & (WS_EX_APPWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) != 0) {
        return;
    }
    if ((style & WS_POPUP) == 0 && (ex_style & (WS_EX_TOOLWINDOW | WS_EX_TOPMOST)) == 0) {
        return;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0) {
        return;
    }

    RECT rc{};
    if (!::GetWindowRect(hwnd, &rc) ||
        (rc.right - rc.left) < 1 ||
        (rc.bottom - rc.top) < 1 ||
        ::MonitorFromRect(&rc, MONITOR_DEFAULTTONULL) == nullptr) {
        return;
    }

    DisarmPendingPopupForegroundHook();
    ForceSetForegroundPopupWindow(hwnd);
}

void ArmPendingPopupForegroundHook(DWORD target_pid, HWND callback_hwnd) noexcept {
    if (target_pid == 0) {
        DisarmPendingPopupForegroundHook();
        return;
    }
    const uint64_t deadline = ::GetTickCount64() + 800;
    if (g_popup_fg_hook != nullptr && g_pending_popup_fg_pid == target_pid) {
        g_pending_popup_fg_callback_hwnd = callback_hwnd;
        g_pending_popup_fg_deadline_ms = deadline;
        return;
    }

    DisarmPendingPopupForegroundHook();
    g_pending_popup_fg_pid = target_pid;
    g_pending_popup_fg_callback_hwnd = callback_hwnd;
    g_pending_popup_fg_deadline_ms = deadline;
    g_popup_fg_hook = ::SetWinEventHook(
        EVENT_OBJECT_SHOW,
        EVENT_OBJECT_SHOW,
        nullptr,
        &TrayPopupShowWinEventProc,
        target_pid,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (g_popup_fg_hook == nullptr) {
        g_pending_popup_fg_pid = 0;
        g_pending_popup_fg_callback_hwnd = nullptr;
        g_pending_popup_fg_deadline_ms = 0;
    }
}

void ActivateTrayTargetWindow(HWND target_hwnd, DWORD target_pid, DWORD /*target_tid*/) noexcept {
    if (target_hwnd == nullptr || !::IsWindow(target_hwnd)) {
        return;
    }

    HWND fg_hwnd = ::GetForegroundWindow();
    DWORD fg_pid = 0;
    const DWORD fg_tid =
        (fg_hwnd != nullptr) ? ::GetWindowThreadProcessId(fg_hwnd, &fg_pid) : 0;

    // If the target process already owns the foreground window (e.g. WM_RBUTTONDOWN already
    // activated target_hwnd or opened and focused a custom popup menu window), do NOT call
    // SetForegroundWindow(target_hwnd) again on WM_RBUTTONUP, which would steal focus away
    // from the newly opened popup menu window and cause it to immediately flash-close!
    if (fg_hwnd != nullptr && target_pid != 0 && fg_pid == target_pid) {
        return;
    }

    const DWORD asfw_pid = (target_pid != 0) ? target_pid : ASFW_ANY;
    (void)::AllowSetForegroundWindow(asfw_pid);

    if (!IsMessageOnlyOrUnactivatableWindow(target_hwnd) &&
        !IsVisibleNormalAppWindow(target_hwnd)) {
        // Avoid bare SetForegroundWindow when LiteShell is not the foreground process:
        // Win32 rejects it under foreground lock and automatically queues HSHELL_FLASH
        // (yellow taskbar flash) on the target app's main window.
        // Note: Cross-thread SetForegroundWindow posts QEVENT_ACTIVATE asynchronously, so
        // GetForegroundWindow() does not update synchronously on return; trust TRUE from Win32k.
        if ((fg_hwnd == nullptr || fg_pid == ::GetCurrentProcessId()) &&
            ::SetForegroundWindow(target_hwnd) != FALSE) {
            DisarmPendingPopupForegroundHook();
            return;
        }

        // Try mask-key pulse before any AttachThreadInput so we avoid detaching foreign
        // thread input queues (PQ) and corrupting Z-order/activation state.
        PulseForegroundMaskKey();
        if (::SetForegroundWindow(target_hwnd) != FALSE) {
            DisarmPendingPopupForegroundHook();
            return;
        }

        // Last-resort single-pair AttachThreadInput (cur_tid <-> fg_tid only; never attach
        // target_tid into a 3-thread PQ chain) with WM_SETCURSOR recovery after detach.
        const DWORD cur_tid = ::GetCurrentThreadId();
        bool attached_fg = false;
        if (fg_tid != 0 && fg_tid != cur_tid && IsWindowThreadResponsiveForAttach(fg_hwnd)) {
            attached_fg = (::AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE);
        }

        const BOOL fallback_ok = ::SetForegroundWindow(target_hwnd);

        if (attached_fg) {
            (void)::AttachThreadInput(cur_tid, fg_tid, FALSE);
            PostSetCursorRecovery(fg_hwnd);
        }

        if (fallback_ok != FALSE || uiaccess::ActivateWindowViaHelper(target_hwnd)) {
            DisarmPendingPopupForegroundHook();
            return;
        }

        fg_hwnd = ::GetForegroundWindow();
        fg_pid = 0;
        if (fg_hwnd != nullptr) {
            (void)::GetWindowThreadProcessId(fg_hwnd, &fg_pid);
        }
        if (target_pid != 0 && fg_pid == target_pid) {
            DisarmPendingPopupForegroundHook();
            return;
        }
    }

    // Modern tray frameworks (WPF NotifyIcon / H.NotifyIcon / Tauri / WinUI) register an
    // HWND_MESSAGE callback window that cannot become foreground before WM_CONTEXTMENU.
    // Because LiteShell uses WS_EX_NOACTIVATE, AllowSetForegroundWindow() fails unless
    // LiteShell temporarily acquires foreground first; once granted, the target app's own
    // SetForegroundWindow(popupHwnd) succeeds synchronously without breaking Mouse.Capture.
    if (fg_pid != ::GetCurrentProcessId() && AcquireForegroundForShellTray(fg_hwnd, fg_tid)) {
        (void)::AllowSetForegroundWindow(asfw_pid);
    }

    // Keep the one-shot EVENT_OBJECT_SHOW hook as fallback for apps that do not call
    // SetForegroundWindow(popupHwnd) themselves.
    ArmPendingPopupForegroundHook(target_pid, target_hwnd);
}

} // namespace

void TrayProtocolParser::DismissActiveTrayMenuIfAny(HWND active_popup_hwnd) noexcept {
    const DWORD self_pid = ::GetCurrentProcessId();

    HWND menu_hwnd = ::FindWindowW(L"#32768", nullptr);
    const bool native_menu_visible =
        (menu_hwnd != nullptr && ::IsWindowVisible(menu_hwnd) != FALSE);

    const HWND fg_hwnd = ::GetForegroundWindow();
    DWORD fg_pid = 0;
    const DWORD fg_tid =
        (fg_hwnd != nullptr) ? ::GetWindowThreadProcessId(fg_hwnd, &fg_pid) : 0;

    if (native_menu_visible || (fg_tid != 0 && IsThreadInWin32MenuMode(fg_tid))) {
        if (fg_tid != 0) {
            GUITHREADINFO gti{};
            gti.cbSize = sizeof(gti);
            if (::GetGUIThreadInfo(fg_tid, &gti) && gti.hwndMenuOwner != nullptr) {
                (void)uiaccess::PostMessageWithFallback(gti.hwndMenuOwner, WM_CANCELMODE, 0, 0);
            }
        }
        if (native_menu_visible) {
            (void)uiaccess::PostMessageWithFallback(menu_hwnd, WM_CANCELMODE, 0, 0);
        }
        if (fg_hwnd != nullptr && fg_pid != self_pid) {
            (void)uiaccess::PostMessageWithFallback(fg_hwnd, WM_CANCELMODE, 0, 0);
        }
        return;
    }

    if (fg_hwnd == nullptr || fg_pid == 0 || fg_pid == self_pid) {
        return;
    }

    const bool fg_is_tracked_popup =
        (active_popup_hwnd != nullptr && fg_hwnd == active_popup_hwnd &&
         ::IsWindowVisible(active_popup_hwnd));

    // Only dismiss a foreground window that TrayPopupSessionTracker explicitly identified
    // as an active tray popup; never heuristically hijack unrelated third-party tool/popup
    // windows (IDE floating panels, PiP, PowerToys, IME/dictionary popups) to Shell_TrayWnd.
    if (fg_is_tracked_popup) {
        (void)uiaccess::PostMessageWithFallback(fg_hwnd, WM_CANCELMODE, 0, 0);
        (void)AcquireForegroundForShellTray(fg_hwnd, fg_tid);
    }
}

bool TrayProtocolParser::DispatchMouseCallback(
    const TrayIconEntry& entry, UINT mouse_msg, PointI screen_pt) noexcept {
    if (entry.hwnd == nullptr || !::IsWindow(entry.hwnd) || entry.callback_message == 0) {
        return false;
    }

    DWORD pid = 0;
    const DWORD tid = ::GetWindowThreadProcessId(entry.hwnd, &pid);

    // Focus handoff before dispatching mouse click events so context menus close properly
    // and never flash-close due to missing foreground activation.
    if (mouse_msg == WM_LBUTTONDOWN || mouse_msg == WM_LBUTTONUP ||
        mouse_msg == WM_RBUTTONDOWN || mouse_msg == WM_RBUTTONUP ||
        mouse_msg == WM_MBUTTONDOWN || mouse_msg == WM_MBUTTONUP ||
        mouse_msg == WM_LBUTTONDBLCLK || mouse_msg == WM_RBUTTONDBLCLK ||
        mouse_msg == WM_CONTEXTMENU) {
        ActivateTrayTargetWindow(entry.hwnd, pid, tid);
    }

    const bool had_menu_before_msg =
        (mouse_msg == WM_RBUTTONUP || mouse_msg == WM_LBUTTONUP) &&
        IsTargetProcessPopupOrMenuActive(entry.hwnd, pid, tid);

    if (entry.version >= NOTIFYICON_VERSION_4) {
        const WPARAM wp = MAKEWPARAM(
            static_cast<WORD>(static_cast<int16_t>(screen_pt.x)),
            static_cast<WORD>(static_cast<int16_t>(screen_pt.y)));
        const LPARAM lp = MAKELPARAM(
            static_cast<WORD>(mouse_msg),
            static_cast<WORD>(entry.uid));

        (void)uiaccess::SendNotifyMessageWithFallback(entry.hwnd, entry.callback_message, wp, lp);

        if (mouse_msg == WM_LBUTTONUP) {
            const bool opened_by_lbutton_up =
                !had_menu_before_msg && IsTargetProcessPopupOrMenuActive(entry.hwnd, pid, tid);
            if (!opened_by_lbutton_up) {
                const LPARAM select_lp =
                    MAKELPARAM(static_cast<WORD>(NIN_SELECT), static_cast<WORD>(entry.uid));
                (void)uiaccess::SendNotifyMessageWithFallback(entry.hwnd, entry.callback_message, wp, select_lp);
            }
        } else if (mouse_msg == WM_RBUTTONUP) {
            if (!IsTargetProcessPopupOrMenuActive(entry.hwnd, pid, tid)) {
                const LPARAM ctx_lp =
                    MAKELPARAM(static_cast<WORD>(WM_CONTEXTMENU), static_cast<WORD>(entry.uid));
                (void)uiaccess::SendNotifyMessageWithFallback(entry.hwnd, entry.callback_message, wp, ctx_lp);
            }
        }
    } else {
        (void)uiaccess::SendNotifyMessageWithFallback(
            entry.hwnd,
            entry.callback_message,
            static_cast<WPARAM>(entry.uid),
            static_cast<LPARAM>(mouse_msg));

        if (entry.version >= NOTIFYICON_VERSION) {
            if (mouse_msg == WM_LBUTTONUP) {
                const bool opened_by_lbutton_up =
                    !had_menu_before_msg && IsTargetProcessPopupOrMenuActive(entry.hwnd, pid, tid);
                if (!opened_by_lbutton_up) {
                    (void)uiaccess::SendNotifyMessageWithFallback(
                        entry.hwnd,
                        entry.callback_message,
                        static_cast<WPARAM>(entry.uid),
                        static_cast<LPARAM>(NIN_SELECT));
                }
            } else if (mouse_msg == WM_RBUTTONUP) {
                if (!IsTargetProcessPopupOrMenuActive(entry.hwnd, pid, tid)) {
                    (void)uiaccess::SendNotifyMessageWithFallback(
                        entry.hwnd,
                        entry.callback_message,
                        static_cast<WPARAM>(entry.uid),
                        static_cast<LPARAM>(WM_CONTEXTMENU));
                }
            }
        }
    }

    return true;
}

void TrayProtocolParser::DispatchBalloonEvent(
    HWND owner_hwnd,
    uint32_t uid,
    uint32_t callback_message,
    uint32_t version,
    UINT nin_msg) noexcept {
    if (owner_hwnd == nullptr || !::IsWindow(owner_hwnd) || callback_message == 0) {
        return;
    }

    if (nin_msg == NIN_BALLOONUSERCLICK) {
        DWORD pid = 0;
        const DWORD tid = ::GetWindowThreadProcessId(owner_hwnd, &pid);
        ActivateTrayTargetWindow(owner_hwnd, pid, tid);
    }

    if (version >= NOTIFYICON_VERSION_4) {
        const LPARAM lp =
            MAKELPARAM(static_cast<WORD>(nin_msg), static_cast<WORD>(uid));
        (void)uiaccess::PostMessageWithFallback(owner_hwnd, callback_message, 0, lp);
    } else {
        (void)uiaccess::PostMessageWithFallback(
            owner_hwnd,
            callback_message,
            static_cast<WPARAM>(uid),
            static_cast<LPARAM>(nin_msg));
    }
}

void TrayProtocolParser::AcknowledgeSilentBalloonNotification(
    const TrayIconEntry& entry) noexcept {
    DispatchBalloonEvent(
        entry.hwnd, entry.uid, entry.callback_message, entry.version, NIN_BALLOONSHOW);
    DispatchBalloonEvent(
        entry.hwnd, entry.uid, entry.callback_message, entry.version, NIN_BALLOONTIMEOUT);
}

size_t TrayProtocolParser::ReapZombieIcons() {
    if (g_popup_fg_hook != nullptr && ::GetTickCount64() > g_pending_popup_fg_deadline_ms) {
        DisarmPendingPopupForegroundHook();
    }
    size_t reaped = 0;
    auto it = entries_.begin();
    while (it != entries_.end()) {
        if (it->hwnd == nullptr || !::IsWindow(it->hwnd)) {
            TrayIconEntry dead = std::move(*it);
            it = entries_.erase(it);
            ++reaped;
            if (changed_callback_) {
                changed_callback_(TrayChangeType::ZombieReaped, dead);
            }
        } else {
            ++it;
        }
    }
    return reaped;
}

namespace {

inline constexpr uint32_t kTraySnapshotMagic = 0x5452534Eu; // "NSRT"
inline constexpr uint32_t kTraySnapshotVersion = 1u;
inline constexpr uint64_t kTraySnapshotTtlMs = 30000u;

#pragma pack(push, 1)
struct TraySnapshotHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t session_id;
    uint32_t entry_count;
    uint64_t saved_tick_ms;
};

struct TraySnapshotEntryHeader {
    uint64_t hwnd_val;
    uint32_t owner_pid;
    uint32_t uid;
    uint32_t callback_message;
    uint32_t version;
    uint32_t state;
    uint8_t has_guid;
    uint8_t reserved[3];
    GUID guid;
    uint32_t exe_path_chars;
    uint32_t tooltip_chars;
    int32_t bmp_width;
    int32_t bmp_height;
    uint64_t pixel_hash;
    uint32_t bmp_bytes;
};
#pragma pack(pop)

[[nodiscard]] bool WriteAllBytes(HANDLE h, const void* data, size_t bytes) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = bytes;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(remaining, static_cast<size_t>(1u << 20)));
        DWORD written = 0;
        if (!::WriteFile(h, ptr, chunk, &written, nullptr) || written != chunk) {
            return false;
        }
        ptr += written;
        remaining -= written;
    }
    return true;
}

[[nodiscard]] bool ReadAllBytes(HANDLE h, void* data, size_t bytes) noexcept {
    auto* ptr = static_cast<uint8_t*>(data);
    size_t remaining = bytes;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(remaining, static_cast<size_t>(1u << 20)));
        DWORD read = 0;
        if (!::ReadFile(h, ptr, chunk, &read, nullptr) || read != chunk) {
            return false;
        }
        ptr += read;
        remaining -= read;
    }
    return true;
}

} // namespace

bool TrayProtocolParser::SaveRestartSnapshot(const std::wstring& snapshot_path) const noexcept {
    if (snapshot_path.empty()) {
        return false;
    }

    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const DWORD self_pid = ::GetCurrentProcessId();

    std::vector<std::pair<const TrayIconEntry*, DWORD>> live_entries;
    live_entries.reserve(entries_.size());
    for (const auto& entry : entries_) {
        if (entry.hwnd == nullptr || !::IsWindow(entry.hwnd)) {
            continue;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(entry.hwnd, &pid);
        if (pid == 0 || pid == self_pid) {
            continue;
        }
        live_entries.emplace_back(&entry, pid);
    }

    if (live_entries.empty()) {
        ::DeleteFileW(snapshot_path.c_str());
        return true;
    }

    const std::wstring tmp_path = snapshot_path + L".tmp";
    HANDLE h = ::CreateFileW(
        tmp_path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    TraySnapshotHeader hdr{};
    hdr.magic = kTraySnapshotMagic;
    hdr.version = kTraySnapshotVersion;
    hdr.session_id = session_id;
    hdr.entry_count = static_cast<uint32_t>(live_entries.size());
    hdr.saved_tick_ms = ::GetTickCount64();

    bool ok = WriteAllBytes(h, &hdr, sizeof(hdr));
    for (const auto& [entry_ptr, owner_pid] : live_entries) {
        if (!ok) {
            break;
        }
        const TrayIconEntry& e = *entry_ptr;
        TraySnapshotEntryHeader eh{};
        eh.hwnd_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e.hwnd));
        eh.owner_pid = owner_pid;
        eh.uid = e.uid;
        eh.callback_message = e.callback_message;
        eh.version = e.version;
        eh.state = e.state;
        eh.has_guid = e.has_guid ? 1u : 0u;
        eh.guid = e.guid;
        eh.exe_path_chars = static_cast<uint32_t>((std::min)(e.exe_path.size(), static_cast<size_t>(2048u)));
        eh.tooltip_chars = static_cast<uint32_t>((std::min)(e.tooltip.size(), static_cast<size_t>(512u)));
        if (e.icon_bitmap.IsValid()) {
            eh.bmp_width = e.icon_bitmap.width;
            eh.bmp_height = e.icon_bitmap.height;
            eh.pixel_hash = e.icon_bitmap.pixel_hash;
            eh.bmp_bytes = static_cast<uint32_t>(e.icon_bitmap.premultiplied_bgra.size());
        }
        ok = WriteAllBytes(h, &eh, sizeof(eh));
        if (ok && eh.exe_path_chars > 0) {
            ok = WriteAllBytes(h, e.exe_path.data(), eh.exe_path_chars * sizeof(wchar_t));
        }
        if (ok && eh.tooltip_chars > 0) {
            ok = WriteAllBytes(h, e.tooltip.data(), eh.tooltip_chars * sizeof(wchar_t));
        }
        if (ok && eh.bmp_bytes > 0) {
            ok = WriteAllBytes(h, e.icon_bitmap.premultiplied_bgra.data(), eh.bmp_bytes);
        }
    }

    ::CloseHandle(h);
    if (!ok) {
        ::DeleteFileW(tmp_path.c_str());
        return false;
    }

    if (!::MoveFileExW(tmp_path.c_str(), snapshot_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        ::DeleteFileW(tmp_path.c_str());
        return false;
    }
    return true;
}

size_t TrayProtocolParser::RestoreRestartSnapshot(const std::wstring& snapshot_path) {
    if (snapshot_path.empty()) {
        return 0;
    }

    HANDLE h = ::CreateFileW(
        snapshot_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }

    struct ScopedSnapshotCleanup {
        HANDLE handle = INVALID_HANDLE_VALUE;
        const std::wstring& path;
        ~ScopedSnapshotCleanup() noexcept {
            if (handle != INVALID_HANDLE_VALUE) {
                ::CloseHandle(handle);
            }
            ::DeleteFileW(path.c_str());
        }
    } cleanup{h, snapshot_path};

    TraySnapshotHeader hdr{};
    if (!ReadAllBytes(h, &hdr, sizeof(hdr))) {
        return 0;
    }

    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const uint64_t now_ms = ::GetTickCount64();
    if (hdr.magic != kTraySnapshotMagic ||
        hdr.version != kTraySnapshotVersion ||
        hdr.session_id != session_id ||
        hdr.entry_count == 0 ||
        hdr.entry_count > kMaxTotalTrayIcons ||
        now_ms < hdr.saved_tick_ms ||
        (now_ms - hdr.saved_tick_ms) > kTraySnapshotTtlMs) {
        return 0;
    }

    const DWORD self_pid = ::GetCurrentProcessId();
    size_t restored = 0;

    for (uint32_t i = 0; i < hdr.entry_count; ++i) {
        TraySnapshotEntryHeader eh{};
        if (!ReadAllBytes(h, &eh, sizeof(eh))) {
            break;
        }
        if (eh.exe_path_chars > 2048u || eh.tooltip_chars > 512u) {
            break;
        }
        const bool has_bmp = (eh.bmp_width > 0 && eh.bmp_height > 0 && eh.bmp_bytes > 0);
        if (has_bmp) {
            if (eh.bmp_width > kMaxDecodedTrayIconDimension ||
                eh.bmp_height > kMaxDecodedTrayIconDimension ||
                eh.bmp_bytes != static_cast<uint32_t>(eh.bmp_width) *
                                    static_cast<uint32_t>(eh.bmp_height) * 4u) {
                break;
            }
        } else if (eh.bmp_bytes != 0) {
            break;
        }

        std::wstring exe_path(eh.exe_path_chars, L'\0');
        if (eh.exe_path_chars > 0 &&
            !ReadAllBytes(h, exe_path.data(), eh.exe_path_chars * sizeof(wchar_t))) {
            break;
        }
        std::wstring tooltip(eh.tooltip_chars, L'\0');
        if (eh.tooltip_chars > 0 &&
            !ReadAllBytes(h, tooltip.data(), eh.tooltip_chars * sizeof(wchar_t))) {
            break;
        }
        std::vector<uint8_t> pixels;
        if (eh.bmp_bytes > 0) {
            pixels.resize(eh.bmp_bytes);
            if (!ReadAllBytes(h, pixels.data(), eh.bmp_bytes)) {
                break;
            }
        }

        const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(eh.hwnd_val));
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            continue;
        }
        DWORD live_pid = 0;
        ::GetWindowThreadProcessId(hwnd, &live_pid);
        if (live_pid == 0 || live_pid != eh.owner_pid || live_pid == self_pid) {
            continue;
        }

        const uint32_t key_flags = (eh.has_guid != 0) ? NIF_GUID : 0u;
        const TrayItemKey key = TrayItemKey::FromFields(key_flags, eh.guid, hwnd, eh.uid);
        if (FindEntryMutable(key, /*allow_hwnd_uid_fallback=*/true) != nullptr) {
            continue;
        }
        if (entries_.size() >= kMaxTotalTrayIcons) {
            break;
        }

        TrayIconEntry entry{};
        entry.key = key;
        entry.hwnd = hwnd;
        entry.uid = eh.uid;
        entry.callback_message = eh.callback_message;
        entry.version = eh.version;
        entry.state = eh.state;
        entry.guid = eh.guid;
        entry.has_guid = key.use_guid;
        entry.exe_path = std::move(exe_path);
        entry.tooltip = std::move(tooltip);
        if (has_bmp) {
            entry.icon_bitmap.width = eh.bmp_width;
            entry.icon_bitmap.height = eh.bmp_height;
            entry.icon_bitmap.pixel_hash = eh.pixel_hash;
            entry.icon_bitmap.premultiplied_bgra = std::move(pixels);
        }
        entry.last_update_tick_ms = now_ms;
        entry.restored_from_snapshot = true;
        entry.snapshot_owner_pid = live_pid;
        entries_.push_back(std::move(entry));
        ++restored;
    }

    return restored;
}

const TrayIconEntry* TrayProtocolParser::FindEntry(const TrayItemKey& key) const noexcept {
    return FindEntryWithFallback(key, false);
}

const TrayIconEntry* TrayProtocolParser::FindEntryWithFallback(
    const TrayItemKey& key, bool allow_hwnd_uid_fallback) const noexcept {
    for (const auto& item : entries_) {
        if (item.key.Matches(key)) {
            return &item;
        }
    }
    if (allow_hwnd_uid_fallback && key.hwnd != nullptr) {
        for (const auto& item : entries_) {
            if (item.key.MatchesHwndUid(key) && (!key.use_guid || !item.key.use_guid)) {
                return &item;
            }
        }
    }
    return nullptr;
}

TrayIconEntry* TrayProtocolParser::FindEntryMutable(
    const TrayItemKey& key, bool allow_hwnd_uid_fallback) noexcept {
    for (auto& item : entries_) {
        if (item.key.Matches(key)) {
            return &item;
        }
    }
    if (allow_hwnd_uid_fallback && key.hwnd != nullptr) {
        for (auto& item : entries_) {
            if (item.key.MatchesHwndUid(key) && (!key.use_guid || !item.key.use_guid)) {
                return &item;
            }
        }
    }
    return nullptr;
}

size_t TrayProtocolParser::CountIconsForProcess(DWORD owner_pid) const noexcept {
    if (owner_pid == 0) {
        return 0;
    }
    size_t count = 0;
    for (const auto& item : entries_) {
        if (item.hwnd == nullptr) {
            continue;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(item.hwnd, &pid);
        if (pid == owner_pid) {
            ++count;
        }
    }
    return count;
}

DecodedIconBitmap TrayProtocolParser::ExtractIconBgraPixels(HICON icon) noexcept {
    DecodedIconBitmap result{};
    if (icon == nullptr) {
        return result;
    }

    ICONINFO ii{};
    if (!::GetIconInfo(icon, &ii)) {
        return result;
    }

    struct ScopedBitmapCleanup {
        HBITMAP mask = nullptr;
        HBITMAP color = nullptr;
        ~ScopedBitmapCleanup() noexcept {
            if (mask) ::DeleteObject(mask);
            if (color) ::DeleteObject(color);
        }
    } cleanup{ii.hbmMask, ii.hbmColor};

    BITMAP bm{};
    HBITMAP target_bmp = ii.hbmColor ? ii.hbmColor : ii.hbmMask;
    if (!target_bmp || ::GetObjectW(target_bmp, sizeof(bm), &bm) == 0) {
        return result;
    }

    const int32_t src_width = bm.bmWidth;
    const int32_t src_height =
        ii.hbmColor ? std::abs(bm.bmHeight) : (std::abs(bm.bmHeight) / 2);
    if (src_width <= 0 || src_height <= 0 ||
        src_width > kMaxSourceIconDimension || src_height > kMaxSourceIconDimension) {
        return result;
    }

    const int32_t max_src_dim = (std::max)(src_width, src_height);
    const int32_t target_max_dim = std::clamp(
        (std::max)(kMinDecodedTrayIconDimension, max_src_dim),
        kMinDecodedTrayIconDimension,
        kMaxDecodedTrayIconDimension);
    const float target_scale = static_cast<float>(target_max_dim) / static_cast<float>(max_src_dim);
    const int32_t target_w = std::clamp(
        static_cast<int32_t>(std::lround(static_cast<float>(src_width) * target_scale)),
        1,
        kMaxDecodedTrayIconDimension);
    const int32_t target_h = std::clamp(
        static_cast<int32_t>(std::lround(static_cast<float>(src_height) * target_scale)),
        1,
        kMaxDecodedTrayIconDimension);

    // Extract native 1:1 pixels first so GDI DrawIconEx never corrupts 32bpp alpha on stretch
    const int32_t native_w = (std::min)(src_width, 256);
    const int32_t native_h = (std::min)(src_height, 256);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = native_w;
    bmi.bmiHeader.biHeight = -native_h; // Top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dib_bits = nullptr;
    HDC screen_dc = ::GetDC(nullptr);
    HDC mem_dc = ::CreateCompatibleDC(screen_dc);
    HBITMAP dib = ::CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);

    if (mem_dc && dib && dib_bits) {
        HGDIOBJ old_bmp = ::SelectObject(mem_dc, dib);
        const size_t native_byte_count =
            static_cast<size_t>(native_w) * static_cast<size_t>(native_h) * 4u;
        std::memset(dib_bits, 0, native_byte_count);

        ::DrawIconEx(mem_dc, 0, 0, icon, native_w, native_h, 0, nullptr, DI_NORMAL);
        ::GdiFlush();

        std::vector<uint8_t> native_pbgra(native_byte_count);
        std::memcpy(native_pbgra.data(), dib_bits, native_byte_count);

        // Premultiply alpha (or perform exact two-pass black/white mask detection for legacy non-alpha icons)
        bool has_any_alpha = false;
        for (size_t i = 3; i < native_byte_count; i += 4) {
            if (native_pbgra[i] != 0) {
                has_any_alpha = true;
                break;
            }
        }

        if (has_any_alpha) {
            for (size_t i = 0; i < native_byte_count; i += 4) {
                const uint32_t a = native_pbgra[i + 3];
                native_pbgra[i + 0] =
                    static_cast<uint8_t>((native_pbgra[i + 0] * a + 127u) / 255u);
                native_pbgra[i + 1] =
                    static_cast<uint8_t>((native_pbgra[i + 1] * a + 127u) / 255u);
                native_pbgra[i + 2] =
                    static_cast<uint8_t>((native_pbgra[i + 2] * a + 127u) / 255u);
            }
        } else {
            // Second pass over white background distinguishes masked transparent pixels from pure-black icon strokes
            std::memset(dib_bits, 0xFF, native_byte_count);
            ::DrawIconEx(mem_dc, 0, 0, icon, native_w, native_h, 0, nullptr, DI_NORMAL);
            ::GdiFlush();
            const auto* white_px = static_cast<const uint8_t*>(dib_bits);
            for (size_t i = 0; i < native_byte_count; i += 4) {
                const bool masked_transparent =
                    (native_pbgra[i + 0] == 0 && native_pbgra[i + 1] == 0 && native_pbgra[i + 2] == 0 &&
                     white_px[i + 0] == 255 && white_px[i + 1] == 255 && white_px[i + 2] == 255);
                native_pbgra[i + 3] = masked_transparent ? 0 : 255;
            }
        }

        result.width = target_w;
        result.height = target_h;
        result.premultiplied_bgra = ResamplePremultipliedBgra(
            native_pbgra, native_w, native_h, target_w, target_h);

        result.pixel_hash = ComputeFnv1aHash(
            result.premultiplied_bgra.data(), result.premultiplied_bgra.size());

        ::SelectObject(mem_dc, old_bmp);
    }

    if (dib) {
        ::DeleteObject(dib);
    }
    if (mem_dc) {
        ::DeleteDC(mem_dc);
    }
    if (screen_dc) {
        ::ReleaseDC(nullptr, screen_dc);
    }

    return result;
}

} // namespace liteshell::os
