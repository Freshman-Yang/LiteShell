#pragma once

#include "core/async/ThreadPool.h"
#include "os/pch.h"
#include "plugins/clipboard/clipboard/HtmlFormatProcessor.h"
#include "plugins/clipboard/clipboard/ImageCodecWic.h"
#include <atomic>
#include <functional>
#include <memory>

namespace liteshell::plugins::clipboard {

class ClipboardMonitor {
public:
    using CaptureCallback = std::function<void(RawClipboardPayload&& payload)>;

    ClipboardMonitor();
    ~ClipboardMonitor();

    ClipboardMonitor(const ClipboardMonitor&) = delete;
    ClipboardMonitor& operator=(const ClipboardMonitor&) = delete;

    void Initialize(
        HWND listener_hwnd,
        core::ThreadPool* thread_pool,
        CaptureCallback on_capture,
        bool enabled = true,
        size_t max_image_bytes = 10ULL * 1024ULL * 1024ULL,
        size_t ignore_office_over_bytes = 16ULL * 1024ULL * 1024ULL);

    void Shutdown() noexcept;

    void SetEnabled(bool enabled) noexcept;
    [[nodiscard]] bool IsEnabled() const noexcept { return enabled_; }

    // Non-blockingly inspects the current OS clipboard once (e.g. on plugin startup).
    void CaptureCurrentClipboardOnce();

    void SetSizeLimits(size_t max_image_bytes, size_t ignore_office_over_bytes) noexcept {
        max_image_bytes_.store(max_image_bytes, std::memory_order_release);
        ignore_office_over_bytes_.store(ignore_office_over_bytes, std::memory_order_release);
    }

    [[nodiscard]] static bool IsStillInSystemClipboard(DWORD captured_seq_num) noexcept;

    // Writes a historical payload back to the system clipboard (or returns true with zero writes
    // if !plain_text_only and captured_seq_num still matches GetClipboardSequenceNumber()).
    // Marks ExcludeClipboardContentFromMonitorProcessing and suppresses self-capture loops.
    [[nodiscard]] bool WritePayloadToClipboard(
        HWND owner_hwnd,
        const RawClipboardPayload& payload,
        bool plain_text_only,
        HWND expected_foreground_target = nullptr,
        DWORD* out_resulting_seq_num = nullptr);

    [[nodiscard]] bool HandleWindowMessage(UINT msg, WPARAM wparam, LPARAM lparam);

private:
    static constexpr UINT_PTR kDebounceTimerId = 0x4C43;
    static constexpr UINT kDebounceDelayMs = 180;
    static constexpr UINT kMsgCaptureCompleted = WM_APP + 39;

    enum class ImageSnapshotKind : uint8_t {
        None = 0,
        PngBytes,
        DibBytes,
        BgraPixels,
    };

    struct ClipboardImageSnapshot {
        ImageSnapshotKind kind = ImageSnapshotKind::None;
        std::vector<uint8_t> bytes;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    enum class WorkerCaptureOutcome : uint8_t {
        Done = 0,
        OwnerBusyRetry = 1,
        TransientRetry = 2,
    };

    void UpdateListenerRegistration(bool want_listening) noexcept;
    void DispatchAsyncCapture(bool ignore_self_seq = false);

    WorkerCaptureOutcome CaptureOnWorkerThread(
        uint32_t current_retry_count,
        bool ignore_self_seq,
        RawClipboardPayload& out_payload);

    bool CopyImageSnapshotLocked(
        ClipboardImageSnapshot& out_snapshot,
        size_t max_png_bytes,
        size_t max_dib_bytes) const;
    bool TryCopyPngLocked(std::vector<uint8_t>& out_png_bytes, size_t max_png_bytes) const;
    bool TryCopyDibLocked(UINT format, std::vector<uint8_t>& out_dib_bytes, size_t max_dib_bytes) const;
    bool TryCopyHBitmapLocked(
        std::vector<uint8_t>& out_bgra_pixels,
        uint32_t& out_w,
        uint32_t& out_h,
        size_t max_raw_bytes) const;
    bool CopyTextAndRichTextLocked(
        RawClipboardPayload& out_payload,
        size_t max_rich_bytes,
        size_t ignore_office_bytes) const;
    static bool ReadRawNullTerminatedBytesLocked(
        UINT format,
        std::vector<uint8_t>& out_bytes,
        size_t max_bytes);

    bool ProcessImageSnapshotToPng(
        ClipboardImageSnapshot& snapshot,
        RawClipboardPayload& out_payload,
        size_t max_image_bytes,
        IWICImagingFactory* wic_factory);
    static void FinalizeTextPayload(RawClipboardPayload& out_payload, uint64_t asset_feature_hash);
    void ClearDelayedDibPngBytes() noexcept;
    void StoreDelayedDibPngSize(size_t png_size) noexcept;
    [[nodiscard]] size_t GetDelayedDibPngSize() const noexcept;

    HWND hwnd_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    std::shared_ptr<std::atomic<bool>> alive_token_;
    bool enabled_{true};
    bool listener_registered_{false};

    bool capture_pending_{false};
    bool capture_again_{false};
    DWORD retry_seq_{0};
    uint32_t retry_count_{0};

    std::atomic<bool> is_self_injecting_{false};
    std::atomic<DWORD> last_self_seq_num_{0};
    std::atomic<size_t> max_image_bytes_{10ULL * 1024ULL * 1024ULL};
    std::atomic<size_t> ignore_office_over_bytes_{16ULL * 1024ULL * 1024ULL};

    CaptureCallback on_capture_;

    UINT cf_png_{0};
    UINT cf_rtf_{0};
    UINT cf_html_{0};
    UINT cf_object_descriptor_{0};
    UINT cf_object_link_{0};
    UINT cf_exclude_history_{0};

    std::atomic<size_t> delayed_dib_png_size_{0};
};

} // namespace liteshell::plugins::clipboard
