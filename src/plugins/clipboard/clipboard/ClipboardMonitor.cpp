#include "plugins/clipboard/clipboard/ClipboardMonitor.h"

#include "common/Hash.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/GlobalMemoryGuard.h"
#include "plugins/clipboard/clipboard/OfficePolicy.h"
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <shellapi.h>
#include <shlobj.h>

namespace liteshell::plugins::clipboard {

namespace {

struct ScopedAtomicBoolReset {
    std::atomic<bool>& flag;
    explicit ScopedAtomicBoolReset(std::atomic<bool>& f) noexcept : flag(f) {
        flag.store(true, std::memory_order_release);
    }
    ~ScopedAtomicBoolReset() noexcept {
        flag.store(false, std::memory_order_release);
    }
};

} // namespace

ClipboardMonitor::ClipboardMonitor() {
    cf_png_ = ::RegisterClipboardFormatW(L"PNG");
    cf_rtf_ = ::RegisterClipboardFormatW(L"Rich Text Format");
    cf_html_ = ::RegisterClipboardFormatW(L"HTML Format");
    cf_object_descriptor_ = ::RegisterClipboardFormatW(L"Object Descriptor");
    cf_object_link_ = ::RegisterClipboardFormatW(L"ObjectLink");
    cf_exclude_history_ = ::RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
}

ClipboardMonitor::~ClipboardMonitor() {
    Shutdown();
}

void ClipboardMonitor::Initialize(
    HWND listener_hwnd,
    core::ThreadPool* thread_pool,
    CaptureCallback on_capture,
    bool enabled,
    size_t max_image_bytes,
    size_t ignore_office_over_bytes) {
    Shutdown();
    alive_token_ = std::make_shared<std::atomic<bool>>(true);
    hwnd_ = listener_hwnd;
    thread_pool_ = thread_pool;
    on_capture_ = std::move(on_capture);
    enabled_ = enabled;
    max_image_bytes_.store(max_image_bytes, std::memory_order_release);
    ignore_office_over_bytes_.store(ignore_office_over_bytes, std::memory_order_release);
    capture_pending_ = false;
    capture_again_ = false;
    retry_seq_ = 0;
    retry_count_ = 0;
    last_self_seq_num_.store(::GetClipboardSequenceNumber(), std::memory_order_release);

    UpdateListenerRegistration(enabled_);
}

void ClipboardMonitor::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    if (hwnd_ && ::IsWindow(hwnd_)) {
        ::KillTimer(hwnd_, kDebounceTimerId);
        if (listener_registered_) {
            ::RemoveClipboardFormatListener(hwnd_);
        }
    }
    ClearDelayedDibPngBytes();
    listener_registered_ = false;
    capture_pending_ = false;
    capture_again_ = false;
    hwnd_ = nullptr;
    thread_pool_ = nullptr;
}

void ClipboardMonitor::SetEnabled(bool enabled) noexcept {
    enabled_ = enabled;
    UpdateListenerRegistration(enabled);
}

void ClipboardMonitor::CaptureCurrentClipboardOnce() {
    if (!enabled_) {
        return;
    }
    DispatchAsyncCapture(/*ignore_self_seq=*/true);
}

void ClipboardMonitor::UpdateListenerRegistration(bool want_listening) noexcept {
    if (!hwnd_ || !::IsWindow(hwnd_)) {
        listener_registered_ = false;
        return;
    }

    if (want_listening && !listener_registered_) {
        (void)::ChangeWindowMessageFilterEx(hwnd_, WM_CLIPBOARDUPDATE, MSGFLT_ALLOW, nullptr);
        last_self_seq_num_.store(::GetClipboardSequenceNumber(), std::memory_order_release);
        listener_registered_ = (::AddClipboardFormatListener(hwnd_) != FALSE);
    } else if (!want_listening && listener_registered_) {
        ::KillTimer(hwnd_, kDebounceTimerId);
        ::RemoveClipboardFormatListener(hwnd_);
        listener_registered_ = false;
        capture_again_ = false;
    }
}

bool ClipboardMonitor::IsStillInSystemClipboard(DWORD captured_seq_num) noexcept {
    if (captured_seq_num == 0) {
        return false;
    }
    const DWORD current_seq = ::GetClipboardSequenceNumber();
    return current_seq != 0 && current_seq == captured_seq_num;
}

void ClipboardMonitor::ClearDelayedDibPngBytes() noexcept {
    delayed_dib_png_size_.store(0, std::memory_order_release);
}

void ClipboardMonitor::StoreDelayedDibPngSize(size_t png_size) noexcept {
    delayed_dib_png_size_.store(png_size, std::memory_order_release);
}

size_t ClipboardMonitor::GetDelayedDibPngSize() const noexcept {
    return delayed_dib_png_size_.load(std::memory_order_acquire);
}

bool ClipboardMonitor::HandleWindowMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
    (void)lparam;
    auto decode_open_clipboard_png_to_dib = [this](size_t expected_size) -> os::ScopedGlobalMem {
        if (cf_png_ == 0 || expected_size == 0) {
            return os::ScopedGlobalMem{};
        }
        HANDLE h_png_clip = ::GetClipboardData(cf_png_);
        if (h_png_clip == nullptr) {
            return os::ScopedGlobalMem{};
        }
        const SIZE_T glob_sz = ::GlobalSize(h_png_clip);
        if (glob_sz == 0) {
            return os::ScopedGlobalMem{};
        }
        const size_t png_len = (std::min)(expected_size, static_cast<size_t>(glob_sz));
        const void* png_ptr = ::GlobalLock(h_png_clip);
        if (png_ptr == nullptr) {
            return os::ScopedGlobalMem{};
        }
        ImageCodecWic local_codec;
        (void)local_codec.EnsureWicFactory();
        os::ScopedGlobalMem h_dib(ImageCodecWic::DecodePngToDibGlobal(
            static_cast<const uint8_t*>(png_ptr), png_len, local_codec.GetFactory()));
        ::GlobalUnlock(h_png_clip);
        return h_dib;
    };

    if (msg == WM_RENDERFORMAT) {
        if (static_cast<UINT>(wparam) == CF_DIB) {
            const size_t expected_sz = GetDelayedDibPngSize();
            if (expected_sz > 0) {
                os::ScopedGlobalMem h_dib = decode_open_clipboard_png_to_dib(expected_sz);
                if (h_dib) {
                    ScopedAtomicBoolReset self_guard(is_self_injecting_);
                    if (::SetClipboardData(CF_DIB, h_dib.Get()) != nullptr) {
                        (void)h_dib.Release();
                        ClearDelayedDibPngBytes();
                        const DWORD post_seq = ::GetClipboardSequenceNumber();
                        if (post_seq != 0) {
                            last_self_seq_num_.store(post_seq, std::memory_order_release);
                        }
                    }
                }
            }
        }
        return true;
    }

    if (msg == WM_RENDERALLFORMATS) {
        const size_t expected_sz = GetDelayedDibPngSize();
        if (expected_sz > 0 && hwnd_ != nullptr && ::GetClipboardOwner() == hwnd_) {
            ScopedAtomicBoolReset self_guard(is_self_injecting_);
            if (::OpenClipboard(hwnd_) != FALSE) {
                if (::GetClipboardOwner() == hwnd_) {
                    os::ScopedGlobalMem h_dib = decode_open_clipboard_png_to_dib(expected_sz);
                    if (h_dib && ::SetClipboardData(CF_DIB, h_dib.Get()) != nullptr) {
                        (void)h_dib.Release();
                    }
                }
                ::CloseClipboard();
                const DWORD post_seq = ::GetClipboardSequenceNumber();
                if (post_seq != 0) {
                    last_self_seq_num_.store(post_seq, std::memory_order_release);
                }
            }
        }
        ClearDelayedDibPngBytes();
        return true;
    }

    if (msg == WM_DESTROYCLIPBOARD) {
        ClearDelayedDibPngBytes();
        return true;
    }
    if (msg == WM_CLIPBOARDUPDATE) {
        if (!enabled_) {
            return true;
        }
        if (is_self_injecting_.load(std::memory_order_acquire)) {
            return true;
        }
        const DWORD seq = ::GetClipboardSequenceNumber();
        if (seq != 0 && seq == last_self_seq_num_.load(std::memory_order_acquire)) {
            return true;
        }
        if (capture_pending_) {
            capture_again_ = true;
        }
        if (hwnd_) {
            // 180ms debounce avoids lock contention when user rapidly presses Ctrl+C -> Ctrl+V
            ::SetTimer(hwnd_, kDebounceTimerId, kDebounceDelayMs, nullptr);
        }
        return true;
    }

    if (msg == WM_TIMER && wparam == kDebounceTimerId) {
        if (hwnd_) {
            ::KillTimer(hwnd_, kDebounceTimerId);
        }
        if (enabled_ && !is_self_injecting_.load(std::memory_order_acquire)) {
            DispatchAsyncCapture();
        }
        return true;
    }

    if (msg == kMsgCaptureCompleted) {
        capture_pending_ = false;
        if (!enabled_ || !hwnd_) {
            return true;
        }

        const auto outcome = static_cast<WorkerCaptureOutcome>(wparam & 0xFF);
        const DWORD start_seq = static_cast<DWORD>(lparam);
        const DWORD current_seq = ::GetClipboardSequenceNumber();
        const DWORD self_seq = last_self_seq_num_.load(std::memory_order_acquire);

        if (capture_again_ || (current_seq != 0 && current_seq != start_seq && current_seq != self_seq)) {
            capture_again_ = false;
            ::SetTimer(hwnd_, kDebounceTimerId, kDebounceDelayMs, nullptr);
        } else if (outcome == WorkerCaptureOutcome::OwnerBusyRetry && retry_count_ < 3) {
            const UINT delay = 150U << (retry_count_++);
            ::SetTimer(hwnd_, kDebounceTimerId, delay, nullptr);
        } else if (outcome == WorkerCaptureOutcome::TransientRetry && retry_count_ < 5) {
            const UINT delay = 120U << (retry_count_++);
            ::SetTimer(hwnd_, kDebounceTimerId, delay, nullptr);
        }
        return true;
    }

    return false;
}

void ClipboardMonitor::DispatchAsyncCapture(bool ignore_self_seq) {
    if (!hwnd_ || !on_capture_ || !alive_token_ || !alive_token_->load(std::memory_order_acquire)) {
        return;
    }
    if (capture_pending_) {
        capture_again_ = true;
        return;
    }

    const DWORD seq = ::GetClipboardSequenceNumber();
    if (!ignore_self_seq && seq != 0 && seq == last_self_seq_num_.load(std::memory_order_acquire)) {
        return;
    }
    if (seq != retry_seq_) {
        retry_seq_ = seq;
        retry_count_ = 0;
    }

    capture_pending_ = true;
    const uint32_t cur_retry = retry_count_;
    const HWND notify_hwnd = hwnd_;
    const auto token = alive_token_;

    auto worker_task = [this, token, notify_hwnd, seq, cur_retry, ignore_self_seq]() {
        if (!token->load(std::memory_order_acquire)) {
            return;
        }

        WorkerCaptureOutcome outcome = WorkerCaptureOutcome::Done;
        {
            RawClipboardPayload payload{};
            outcome = CaptureOnWorkerThread(cur_retry, ignore_self_seq, payload);

            if (outcome == WorkerCaptureOutcome::Done &&
                payload.kind != ClipPayloadKind::Empty &&
                token->load(std::memory_order_acquire) &&
                on_capture_) {
                on_capture_(std::move(payload));
            }
        }

        if (token->load(std::memory_order_acquire) && notify_hwnd && ::IsWindow(notify_hwnd)) {
            ::PostMessageW(
                notify_hwnd,
                kMsgCaptureCompleted,
                static_cast<WPARAM>(outcome),
                static_cast<LPARAM>(seq));
        }
    };

    if (thread_pool_) {
        thread_pool_->SubmitMta(std::move(worker_task));
    } else {
        worker_task();
    }
}

ClipboardMonitor::WorkerCaptureOutcome ClipboardMonitor::CaptureOnWorkerThread(
    uint32_t current_retry_count,
    bool ignore_self_seq,
    RawClipboardPayload& out_payload) {
    out_payload = RawClipboardPayload{};

    if (is_self_injecting_.load(std::memory_order_acquire)) {
        return WorkerCaptureOutcome::Done;
    }
    const DWORD pre_open_seq = ::GetClipboardSequenceNumber();
    const DWORD self_seq = last_self_seq_num_.load(std::memory_order_acquire);
    if (!ignore_self_seq && self_seq != 0 && pre_open_seq == self_seq) {
        return WorkerCaptureOutcome::Done;
    }

    // 1. 15ms owner liveness probe on background worker (avoids mutual stall with Word)
    if (HWND clip_owner = ::GetClipboardOwner()) {
        DWORD_PTR dummy_res = 0;
        ::SetLastError(ERROR_SUCCESS);
        if (::SendMessageTimeoutW(
                clip_owner,
                WM_NULL,
                0,
                0,
                SMTO_ABORTIFHUNG | SMTO_NORMAL,
                15,
                &dummy_res) == 0) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_TIMEOUT && current_retry_count < 3) {
                return WorkerCaptureOutcome::OwnerBusyRetry;
            }
        }
    }

    const bool is_spreadsheet_owner = OfficePolicy::IsSpreadsheetClipboardOwner();
    const size_t max_img_bytes = max_image_bytes_.load(std::memory_order_acquire);
    const size_t ignore_office_bytes = ignore_office_over_bytes_.load(std::memory_order_acquire);

    // 2. OpenClipboard on background worker
    os::ScopedClipboard clip = os::ScopedClipboard::Open(nullptr, 5, 10);
    if (!clip.IsOpen()) {
        return WorkerCaptureOutcome::TransientRetry;
    }

    const DWORD locked_seq = ::GetClipboardSequenceNumber();
    if (!ignore_self_seq && self_seq != 0 && locked_seq == self_seq) {
        return WorkerCaptureOutcome::Done;
    }

    // 3. Privacy exclusion check inside the clipboard lock
    if (OfficePolicy::IsPrivacyExcludedInOpenClipboard()) {
        return WorkerCaptureOutcome::Done;
    }

    // LiteClip intentionally only captures PlainText, RichText, and Image (never CF_HDROP),
    // so Explorer file copy/paste is never intercepted.
    const bool has_rtf = (cf_rtf_ != 0 && ::IsClipboardFormatAvailable(cf_rtf_) != FALSE);
    const bool has_html = (cf_html_ != 0 && ::IsClipboardFormatAvailable(cf_html_) != FALSE);
    const bool has_unicode_text = (::IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE);
    const bool has_image =
        (cf_png_ != 0 && ::IsClipboardFormatAvailable(cf_png_) != FALSE) ||
        (::IsClipboardFormatAvailable(CF_DIBV5) != FALSE) ||
        (::IsClipboardFormatAvailable(CF_DIB) != FALSE) ||
        (::IsClipboardFormatAvailable(CF_BITMAP) != FALSE);

    if (!has_rtf && !has_html && !has_unicode_text && !has_image) {
        if (::CountClipboardFormats() == 0) {
            return WorkerCaptureOutcome::TransientRetry;
        }
        return WorkerCaptureOutcome::Done;
    }

    // 4. Determine Image vs Text/RichText priority via EnumClipboardFormats order (1:1 with LiteClip)
    bool image_before_text = false;
    for (UINT fmt = ::EnumClipboardFormats(0); fmt != 0; fmt = ::EnumClipboardFormats(fmt)) {
        if (fmt == CF_UNICODETEXT || (cf_html_ != 0 && fmt == cf_html_)) {
            image_before_text = false;
            break;
        }
        if ((cf_png_ != 0 && fmt == cf_png_) || fmt == CF_DIBV5 || fmt == CF_DIB || fmt == CF_BITMAP) {
            image_before_text = true;
            break;
        }
    }

    const bool prefer_text = has_unicode_text
        ? (!has_image || !image_before_text || has_html || has_rtf)
        : (has_html || has_rtf);

    const size_t effective_max_png = is_spreadsheet_owner
        ? (std::min)(max_img_bytes, ignore_office_bytes)
        : max_img_bytes;
    const size_t raw_dib_cap = (max_img_bytes <= (SIZE_MAX / 4))
        ? (std::min<size_t>)(256ULL * 1024ULL * 1024ULL, max_img_bytes * 6)
        : (256ULL * 1024ULL * 1024ULL);
    const size_t effective_max_dib = is_spreadsheet_owner
        ? (std::min)(raw_dib_cap, ignore_office_bytes)
        : raw_dib_cap;
    const size_t max_rich_bytes = (std::max<size_t>)(max_img_bytes, 32ULL * 1024ULL * 1024ULL);

    ImageCodecWic local_codec;
    bool codec_initialized = false;
    auto get_wic_factory = [&]() -> IWICImagingFactory* {
        if (!codec_initialized) {
            codec_initialized = true;
            (void)local_codec.EnsureWicFactory();
        }
        return local_codec.GetFactory();
    };

    // ========================================================================
    // Branch 1: Text / RichText Preferred
    // ========================================================================
    if (prefer_text) {
        if (CopyTextAndRichTextLocked(out_payload, max_rich_bytes, ignore_office_bytes)) {
            out_payload.clipboard_seq_num = ::GetClipboardSequenceNumber();

            bool is_textless = IsAllWhitespace(out_payload.plain_text);
            if (is_textless) {
                out_payload.plain_text.clear();
            }

            const bool skip_office_bitmap =
                !out_payload.plain_text.empty() && is_spreadsheet_owner &&
                OfficePolicy::ShouldSkipOversizedOfficeImage(
                    out_payload.plain_text,
                    out_payload.html_bytes.size(),
                    ignore_office_bytes);

            ClipboardImageSnapshot fallback_img_snapshot;
            const bool has_fallback_snapshot =
                is_textless && has_image && !skip_office_bitmap &&
                CopyImageSnapshotLocked(fallback_img_snapshot, effective_max_png, effective_max_dib);

            clip.CloseNow();

            std::vector<uint8_t> first_rich_img_bytes;
            uint64_t asset_feature_hash = 0;
            bool html_img_before_text = false;
            if (!out_payload.html_bytes.empty()) {
                HtmlFormatProcessor::AnalyzeAndPrepareHtmlResources(
                    out_payload.html_bytes,
                    out_payload.html_local_asset_files,
                    &first_rich_img_bytes,
                    &asset_feature_hash,
                    max_rich_bytes,
                    &html_img_before_text);

                if (is_textless) {
                    out_payload.plain_text = ExtractPlainTextFromCfHtml(out_payload.html_bytes);
                    is_textless = IsAllWhitespace(out_payload.plain_text);
                    if (is_textless) {
                        out_payload.plain_text.clear();
                    }
                }
            }

            FinalizeTextPayload(out_payload, asset_feature_hash);

            bool extracted_thumb = false;
            auto try_transcode_rich_img = [&](const std::vector<uint8_t>& raw_bytes, bool img_first) -> bool {
                if (raw_bytes.empty()) {
                    return false;
                }
                uint32_t w = 0, h = 0;
                if (ImageCodecWic::TranscodeMemoryToPng(
                        raw_bytes.data(),
                        raw_bytes.size(),
                        out_payload.png_bytes,
                        w,
                        h,
                        kRichTextThumbnailMaxDim,
                        get_wic_factory()) &&
                    !out_payload.png_bytes.empty() &&
                    out_payload.png_bytes.size() <= max_img_bytes) {
                    out_payload.img_width = w;
                    out_payload.img_height = h;
                    out_payload.image_before_text = img_first;
                    return true;
                }
                out_payload.png_bytes.clear();
                return false;
            };

            if (try_transcode_rich_img(first_rich_img_bytes, html_img_before_text)) {
                extracted_thumb = true;
            } else if (!out_payload.rtf_bytes.empty()) {
                std::vector<uint8_t> rtf_img_bytes;
                bool rtf_img_before_text = false;
                if (ExtractFirstRtfPictBytes(
                        out_payload.rtf_bytes, rtf_img_bytes, max_rich_bytes, &rtf_img_before_text)) {
                    const bool img_first = (!out_payload.html_bytes.empty() && !first_rich_img_bytes.empty())
                        ? html_img_before_text
                        : rtf_img_before_text;
                    extracted_thumb = try_transcode_rich_img(rtf_img_bytes, img_first);
                }
            }

            if (!extracted_thumb && is_textless && has_fallback_snapshot) {
                RawClipboardPayload img_payload{};
                if (ProcessImageSnapshotToPng(
                        fallback_img_snapshot, img_payload, max_img_bytes, get_wic_factory())) {
                    out_payload.png_bytes = std::move(img_payload.png_bytes);
                    out_payload.thumb_png_bytes = std::move(img_payload.thumb_png_bytes);
                    out_payload.img_width = img_payload.img_width;
                    out_payload.img_height = img_payload.img_height;
                    out_payload.html_bytes.clear();
                    out_payload.html_local_asset_files.clear();
                    out_payload.rtf_bytes.clear();
                    asset_feature_hash = 0;
                    extracted_thumb = true;
                }
            }

            if (is_textless) {
                if (extracted_thumb) {
                    out_payload.plain_text.clear();
                    out_payload.kind = ClipPayloadKind::Image;
                    uint64_t img_hash = ComputeFnv1aHash(
                        out_payload.png_bytes.data(),
                        out_payload.png_bytes.size(),
                        kFnv1aOffsetBasis64);
                    if (asset_feature_hash != 0) {
                        img_hash ^= asset_feature_hash;
                        img_hash *= kFnv1aPrime64;
                    }
                    out_payload.content_hash = img_hash;
                } else {
                    out_payload = RawClipboardPayload{};
                }
            }
            return WorkerCaptureOutcome::Done;
        }

        if (has_image) {
            ClipboardImageSnapshot image_snapshot;
            if (CopyImageSnapshotLocked(image_snapshot, effective_max_png, effective_max_dib)) {
                const DWORD post_img_seq = ::GetClipboardSequenceNumber();
                clip.CloseNow();
                if (ProcessImageSnapshotToPng(image_snapshot, out_payload, max_img_bytes, get_wic_factory())) {
                    out_payload.clipboard_seq_num = post_img_seq;
                    return WorkerCaptureOutcome::Done;
                }
            }
        }
        return WorkerCaptureOutcome::Done;
    }

    // ========================================================================
    // Branch 2: Pure Image Preferred / Fallback Text
    // ========================================================================
    ClipboardImageSnapshot image_snapshot;
    const bool has_image_snapshot =
        has_image && CopyImageSnapshotLocked(image_snapshot, effective_max_png, effective_max_dib);

    RawClipboardPayload fallback_text_payload;
    const bool has_fallback_text =
        !has_image_snapshot && (has_unicode_text || has_html || has_rtf) &&
        CopyTextAndRichTextLocked(fallback_text_payload, max_rich_bytes, ignore_office_bytes);

    const DWORD final_seq_num = ::GetClipboardSequenceNumber();
    clip.CloseNow();

    if (has_image_snapshot &&
        ProcessImageSnapshotToPng(image_snapshot, out_payload, max_img_bytes, get_wic_factory())) {
        out_payload.clipboard_seq_num = final_seq_num;
        return WorkerCaptureOutcome::Done;
    }

    if (has_fallback_text) {
        out_payload = std::move(fallback_text_payload);
        out_payload.clipboard_seq_num = final_seq_num;

        bool is_textless = IsAllWhitespace(out_payload.plain_text);
        if (is_textless) {
            out_payload.plain_text.clear();
        }

        std::vector<uint8_t> first_rich_img_bytes;
        uint64_t asset_feature_hash = 0;
        bool html_img_before_text = false;
        if (!out_payload.html_bytes.empty()) {
            HtmlFormatProcessor::AnalyzeAndPrepareHtmlResources(
                out_payload.html_bytes,
                out_payload.html_local_asset_files,
                &first_rich_img_bytes,
                &asset_feature_hash,
                max_rich_bytes,
                &html_img_before_text);

            if (is_textless) {
                out_payload.plain_text = ExtractPlainTextFromCfHtml(out_payload.html_bytes);
                is_textless = IsAllWhitespace(out_payload.plain_text);
                if (is_textless) {
                    out_payload.plain_text.clear();
                }
            }
        }

        FinalizeTextPayload(out_payload, asset_feature_hash);

        bool extracted_thumb = false;
        auto try_transcode_rich_img = [&](const std::vector<uint8_t>& raw_bytes, bool img_first) -> bool {
            if (raw_bytes.empty()) {
                return false;
            }
            uint32_t w = 0, h = 0;
            if (ImageCodecWic::TranscodeMemoryToPng(
                    raw_bytes.data(),
                    raw_bytes.size(),
                    out_payload.png_bytes,
                    w,
                    h,
                    kRichTextThumbnailMaxDim,
                    get_wic_factory()) &&
                !out_payload.png_bytes.empty() &&
                out_payload.png_bytes.size() <= max_img_bytes) {
                out_payload.img_width = w;
                out_payload.img_height = h;
                out_payload.image_before_text = img_first;
                return true;
            }
            out_payload.png_bytes.clear();
            return false;
        };

        if (try_transcode_rich_img(first_rich_img_bytes, html_img_before_text)) {
            extracted_thumb = true;
        } else if (!out_payload.rtf_bytes.empty()) {
            std::vector<uint8_t> rtf_img_bytes;
            bool rtf_img_before_text = false;
            if (ExtractFirstRtfPictBytes(
                    out_payload.rtf_bytes, rtf_img_bytes, max_rich_bytes, &rtf_img_before_text)) {
                const bool img_first = (!out_payload.html_bytes.empty() && !first_rich_img_bytes.empty())
                    ? html_img_before_text
                    : rtf_img_before_text;
                extracted_thumb = try_transcode_rich_img(rtf_img_bytes, img_first);
            }
        }

        if (is_textless) {
            if (extracted_thumb) {
                out_payload.plain_text.clear();
                out_payload.kind = ClipPayloadKind::Image;
                uint64_t img_hash = ComputeFnv1aHash(
                    out_payload.png_bytes.data(),
                    out_payload.png_bytes.size(),
                    kFnv1aOffsetBasis64);
                if (asset_feature_hash != 0) {
                    img_hash ^= asset_feature_hash;
                    img_hash *= kFnv1aPrime64;
                }
                out_payload.content_hash = img_hash;
            } else {
                out_payload = RawClipboardPayload{};
            }
        }
    }

    return WorkerCaptureOutcome::Done;
}

bool ClipboardMonitor::CopyImageSnapshotLocked(
    ClipboardImageSnapshot& out_snapshot,
    size_t max_png_bytes,
    size_t max_dib_bytes) const {
    out_snapshot = ClipboardImageSnapshot{};

    if (cf_png_ != 0 && ::IsClipboardFormatAvailable(cf_png_)) {
        if (TryCopyPngLocked(out_snapshot.bytes, max_png_bytes)) {
            out_snapshot.kind = ImageSnapshotKind::PngBytes;
            return true;
        }
    }

    if (::IsClipboardFormatAvailable(CF_DIBV5)) {
        if (TryCopyDibLocked(CF_DIBV5, out_snapshot.bytes, max_dib_bytes)) {
            out_snapshot.kind = ImageSnapshotKind::DibBytes;
            return true;
        }
    }

    if (::IsClipboardFormatAvailable(CF_DIB)) {
        if (TryCopyDibLocked(CF_DIB, out_snapshot.bytes, max_dib_bytes)) {
            out_snapshot.kind = ImageSnapshotKind::DibBytes;
            return true;
        }
    }

    if (::IsClipboardFormatAvailable(CF_BITMAP)) {
        if (TryCopyHBitmapLocked(out_snapshot.bytes, out_snapshot.width, out_snapshot.height, max_dib_bytes)) {
            out_snapshot.kind = ImageSnapshotKind::BgraPixels;
            return true;
        }
    }

    return false;
}

bool ClipboardMonitor::TryCopyPngLocked(std::vector<uint8_t>& out_png_bytes, size_t max_png_bytes) const {
    out_png_bytes.clear();
    HGLOBAL h_data = ::GetClipboardData(cf_png_);
    if (!h_data) {
        return false;
    }
    os::ScopedGlobalLock lock(h_data);
    if (!lock || lock.Size() < 33 || lock.Size() > max_png_bytes) {
        return false;
    }

    size_t actual_png_size = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!ValidatePngAndFindActualSize(lock.Bytes(), lock.Size(), actual_png_size, w, h) ||
        actual_png_size > max_png_bytes) {
        return false;
    }

    try {
        out_png_bytes.assign(lock.Bytes(), lock.Bytes() + actual_png_size);
    } catch (...) {
        out_png_bytes.clear();
        return false;
    }
    return true;
}

bool ClipboardMonitor::TryCopyDibLocked(
    UINT format,
    std::vector<uint8_t>& out_dib_bytes,
    size_t max_dib_bytes) const {
    out_dib_bytes.clear();
    HGLOBAL h_dib = ::GetClipboardData(format);
    if (!h_dib) {
        return false;
    }
    os::ScopedGlobalLock lock(h_dib);
    if (!lock || lock.Size() < sizeof(BITMAPINFOHEADER) || lock.Size() > max_dib_bytes) {
        return false;
    }

    uint32_t w = 0, h = 0;
    bool is_top_down = false;
    uint16_t bit_count = 0;
    DWORD compression = 0;
    size_t pixel_offset = 0;
    size_t src_stride = 0;
    size_t required_pixel_bytes = 0;

    if (!ValidateDibHeaderAndRange(
            lock.Bytes(),
            lock.Size(),
            w,
            h,
            is_top_down,
            bit_count,
            compression,
            pixel_offset,
            src_stride,
            required_pixel_bytes)) {
        return false;
    }

    const size_t copy_bytes = pixel_offset + required_pixel_bytes;
    if (copy_bytes > max_dib_bytes) {
        return false;
    }

    try {
        out_dib_bytes.assign(lock.Bytes(), lock.Bytes() + copy_bytes);
    } catch (...) {
        out_dib_bytes.clear();
        return false;
    }
    return true;
}

bool ClipboardMonitor::TryCopyHBitmapLocked(
    std::vector<uint8_t>& out_bgra_pixels,
    uint32_t& out_w,
    uint32_t& out_h,
    size_t max_raw_bytes) const {
    out_bgra_pixels.clear();
    out_w = 0;
    out_h = 0;

    auto h_bitmap = static_cast<HBITMAP>(::GetClipboardData(CF_BITMAP));
    if (!h_bitmap) {
        return false;
    }

    BITMAP bm{};
    if (::GetObjectW(h_bitmap, sizeof(BITMAP), &bm) != sizeof(BITMAP)) {
        return false;
    }
    if (bm.bmWidth <= 0 || bm.bmHeight == 0) {
        return false;
    }

    const int64_t raw_h = static_cast<int64_t>(bm.bmHeight);
    const int64_t abs_h = (raw_h < 0) ? -raw_h : raw_h;
    const uint32_t width = static_cast<uint32_t>(bm.bmWidth);
    if (abs_h <= 0 || abs_h > static_cast<int64_t>(kMaxClipImageDim) || width > kMaxClipImageDim) {
        return false;
    }
    const uint32_t height = static_cast<uint32_t>(abs_h);

    const size_t stride = static_cast<size_t>(width) * 4ULL;
    if (stride > (max_raw_bytes / static_cast<size_t>(height))) {
        return false;
    }
    const size_t total_bytes = stride * static_cast<size_t>(height);
    if (!FitsWicBuffer(total_bytes)) {
        return false;
    }

    try {
        out_bgra_pixels.resize(total_bytes);
    } catch (...) {
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(width);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(height);
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC hdc_screen = ::GetDC(nullptr);
    if (!hdc_screen) {
        out_bgra_pixels.clear();
        return false;
    }

    const int copied_lines = ::GetDIBits(
        hdc_screen,
        h_bitmap,
        0,
        height,
        out_bgra_pixels.data(),
        &bmi,
        DIB_RGB_COLORS);
    ::ReleaseDC(nullptr, hdc_screen);

    if (copied_lines != static_cast<int>(height)) {
        out_bgra_pixels.clear();
        return false;
    }

    for (size_t i = 3; i < out_bgra_pixels.size(); i += 4) {
        out_bgra_pixels[i] = 0xFFU;
    }

    out_w = width;
    out_h = height;
    return true;
}

bool ClipboardMonitor::ReadRawNullTerminatedBytesLocked(
    UINT format,
    std::vector<uint8_t>& out_bytes,
    size_t max_bytes) {
    out_bytes.clear();
    if (format == 0 || !::IsClipboardFormatAvailable(format)) {
        return false;
    }

    HGLOBAL h_data = ::GetClipboardData(format);
    if (!h_data) {
        return false;
    }
    os::ScopedGlobalLock lock(h_data);
    if (!lock || lock.Size() == 0) {
        return false;
    }

    const uint8_t* byte_ptr = lock.Bytes();
    const size_t scan_limit = (std::min)(lock.Size(), max_bytes);

    size_t valid_len = scan_limit;
    if (const void* first_null = std::memchr(byte_ptr, 0, scan_limit)) {
        valid_len = static_cast<size_t>(static_cast<const uint8_t*>(first_null) - byte_ptr);
    } else if (lock.Size() > max_bytes) {
        return false;
    }

    if (valid_len == 0) {
        return false;
    }

    try {
        out_bytes.assign(byte_ptr, byte_ptr + valid_len);
    } catch (...) {
        out_bytes.clear();
        return false;
    }
    return true;
}

bool ClipboardMonitor::CopyTextAndRichTextLocked(
    RawClipboardPayload& out_payload,
    size_t max_rich_bytes,
    size_t ignore_office_bytes) const {
    out_payload.plain_text.clear();
    out_payload.html_bytes.clear();
    out_payload.rtf_bytes.clear();
    out_payload.html_local_asset_files.clear();

    size_t text_byte_size = 0;
    PlainTextMetrics metrics{};

    if (::IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        if (HGLOBAL h_text = ::GetClipboardData(CF_UNICODETEXT)) {
            os::ScopedGlobalLock lock(h_text);
            if (lock && lock.Size() >= sizeof(wchar_t)) {
                const auto* wch_ptr = static_cast<const wchar_t*>(lock.Get());
                const size_t max_chars = (std::min<size_t>)(lock.Size() / sizeof(wchar_t), 8ULL * 1024ULL * 1024ULL);

                size_t char_len = max_chars;
                if (const wchar_t* null_pos = std::wmemchr(wch_ptr, L'\0', max_chars)) {
                    char_len = static_cast<size_t>(null_pos - wch_ptr);
                }
                if (char_len > 0 && os::IsHighSurrogateChar(wch_ptr[char_len - 1])) {
                    --char_len;
                }
                if (char_len > 0) {
                    try {
                        out_payload.plain_text.assign(wch_ptr, char_len);
                    } catch (...) {
                        return false;
                    }
                    text_byte_size = char_len * sizeof(wchar_t);
                    metrics = OfficePolicy::AnalyzePlainTextMetrics(out_payload.plain_text);
                }
            }
        }
    }

    if (text_byte_size > TierLimits::kGreenLargePlainTextBytes ||
        metrics.total_lines > TierLimits::kGreenLargeTotalLines) {
        return !IsAllWhitespace(out_payload.plain_text);
    }

    const bool has_word_ole_hints =
        (cf_object_descriptor_ != 0 && ::IsClipboardFormatAvailable(cf_object_descriptor_)) ||
        (cf_object_link_ != 0 && ::IsClipboardFormatAvailable(cf_object_link_));

    bool allow_try_rtf = true;
    const uint64_t safe_doc_bytes = (std::min<uint64_t>)(TierLimits::kSafeDocFileBytes, ignore_office_bytes * 2ULL);

    if (has_word_ole_hints) {
        const uint64_t doc_size =
            OfficePolicy::SniffWordDocumentSizeFromClipboard(cf_object_descriptor_, cf_object_link_);
        const bool is_green_zone = (doc_size > 0 && doc_size <= safe_doc_bytes);

        if (is_green_zone) {
            allow_try_rtf = (metrics.empty_lines <= TierLimits::kGreenSmallMaxEmptyLines &&
                             text_byte_size <= TierLimits::kGreenSmallMaxPlainTextBytes);
        } else {
            if (metrics.empty_lines > TierLimits::kAlertMediumMaxEmptyLines ||
                metrics.total_lines > TierLimits::kAlertMediumMaxTotalLines ||
                text_byte_size > TierLimits::kAlertMediumMaxPlainTextBytes) {
                return !IsAllWhitespace(out_payload.plain_text);
            }

            allow_try_rtf = (metrics.empty_lines <= TierLimits::kAlertSmallMaxEmptyLines &&
                             metrics.total_lines <= TierLimits::kAlertSmallMaxTotalLines &&
                             text_byte_size <= TierLimits::kAlertSmallMaxPlainTextBytes);
        }
    } else {
        allow_try_rtf = (text_byte_size <= TierLimits::kGreenSmallMaxPlainTextBytes);
    }

    const bool offers_html = (cf_html_ != 0 && ::IsClipboardFormatAvailable(cf_html_));
    bool has_html = false;
    uint64_t html_fetch_elapsed_ms = 0;

    if (offers_html) {
        const uint64_t t0 = ::GetTickCount64();
        has_html = ReadRawNullTerminatedBytesLocked(cf_html_, out_payload.html_bytes, max_rich_bytes);
        html_fetch_elapsed_ms = ::GetTickCount64() - t0;
    }

    bool allow_read_rtf = false;
    const uint64_t max_small_img_total = (std::min<uint64_t>)(ignore_office_bytes, TierLimits::kSmallMaxTotalImgBytes);
    if (allow_try_rtf && html_fetch_elapsed_ms <= TierLimits::kMaxHtmlFetchMsForRtf) {
        if (has_html) {
            allow_read_rtf = OfficePolicy::EvaluateHtmlForSmallTier(out_payload.html_bytes, max_small_img_total);
        } else if (!offers_html) {
            allow_read_rtf = true;
        }
    }

    bool has_rtf = false;
    if (allow_read_rtf && cf_rtf_ != 0 && ::IsClipboardFormatAvailable(cf_rtf_)) {
        has_rtf = ReadRawNullTerminatedBytesLocked(cf_rtf_, out_payload.rtf_bytes, max_rich_bytes);
    }

    if (!has_html && !has_rtf && IsAllWhitespace(out_payload.plain_text)) {
        out_payload.plain_text.clear();
        return false;
    }

    return !out_payload.plain_text.empty() || has_html || has_rtf;
}

bool ClipboardMonitor::ProcessImageSnapshotToPng(
    ClipboardImageSnapshot& snapshot,
    RawClipboardPayload& out_payload,
    size_t max_image_bytes,
    IWICImagingFactory* wic_factory) {
    out_payload.png_bytes.clear();
    out_payload.thumb_png_bytes.clear();
    if (snapshot.kind == ImageSnapshotKind::None || snapshot.bytes.empty()) {
        return false;
    }

    uint32_t width = 0;
    uint32_t height = 0;
    bool extracted = false;

    switch (snapshot.kind) {
        case ImageSnapshotKind::PngBytes:
            if (ImageCodecWic::ReadImageDimensions(
                    snapshot.bytes.data(), snapshot.bytes.size(), width, height, wic_factory)) {
                out_payload.png_bytes = std::move(snapshot.bytes);
                extracted = true;
            }
            break;
        case ImageSnapshotKind::DibBytes:
            extracted = ImageCodecWic::EncodeDibToPng(
                snapshot.bytes.data(),
                snapshot.bytes.size(),
                out_payload.png_bytes,
                width,
                height,
                wic_factory);
            break;
        case ImageSnapshotKind::BgraPixels:
            extracted = ImageCodecWic::EncodeBgraPixelsToPng(
                snapshot.bytes.data(),
                snapshot.bytes.size(),
                snapshot.width,
                snapshot.height,
                out_payload.png_bytes,
                width,
                height,
                wic_factory);
            break;
        default:
            break;
    }

    snapshot.bytes.clear();
    snapshot.bytes.shrink_to_fit();

    if (!extracted || out_payload.png_bytes.empty() ||
        out_payload.png_bytes.size() > max_image_bytes ||
        width == 0 || height == 0) {
        out_payload.png_bytes.clear();
        out_payload.png_bytes.shrink_to_fit();
        return false;
    }

    if (width > 640U || height > 360U) {
        uint32_t thumb_w = 0;
        uint32_t thumb_h = 0;
        if (!ImageCodecWic::TranscodeMemoryToPng(
                out_payload.png_bytes.data(),
                out_payload.png_bytes.size(),
                out_payload.thumb_png_bytes,
                thumb_w,
                thumb_h,
                640U,
                wic_factory) ||
            out_payload.thumb_png_bytes.empty() ||
            out_payload.thumb_png_bytes.size() >= out_payload.png_bytes.size()) {
            out_payload.thumb_png_bytes.clear();
            out_payload.thumb_png_bytes.shrink_to_fit();
        }
    }

    out_payload.kind = ClipPayloadKind::Image;
    out_payload.img_width = width;
    out_payload.img_height = height;
    out_payload.content_hash = ComputeFnv1aHash(
        out_payload.png_bytes.data(),
        out_payload.png_bytes.size(),
        kFnv1aOffsetBasis64);
    return true;
}

void ClipboardMonitor::FinalizeTextPayload(RawClipboardPayload& out_payload, uint64_t asset_feature_hash) {
    out_payload.kind = (!out_payload.html_bytes.empty() || !out_payload.rtf_bytes.empty())
        ? ClipPayloadKind::RichText
        : ClipPayloadKind::PlainText;

    uint64_t hash = ComputeFnv1aHash(
        out_payload.plain_text.data(),
        out_payload.plain_text.size() * sizeof(wchar_t),
        kFnv1aOffsetBasis64);

    if (!out_payload.html_bytes.empty()) {
        std::vector<uint8_t> norm_html = out_payload.html_bytes;
        NormalizeWordHtmlForClipboardRestore(norm_html);
        const std::string_view html_view(reinterpret_cast<const char*>(norm_html.data()), norm_html.size());
        hash = ComputeCanonicalHtmlFragmentHash(html_view, hash);
        if (asset_feature_hash != 0) {
            hash ^= asset_feature_hash;
            hash *= kFnv1aPrime64;
        }
    } else if (!out_payload.rtf_bytes.empty()) {
        hash = ComputeCanonicalRtfHash(out_payload.rtf_bytes, hash);
    }

    out_payload.content_hash = hash;
}

bool ClipboardMonitor::WritePayloadToClipboard(
    HWND owner_hwnd,
    const RawClipboardPayload& payload,
    bool plain_text_only,
    HWND expected_foreground_target,
    DWORD* out_resulting_seq_num) {
    if (out_resulting_seq_num) {
        *out_resulting_seq_num = 0;
    }

    // Zero-write passthrough when the item's original data is still untouched in the system clipboard
    if (!plain_text_only && IsStillInSystemClipboard(payload.clipboard_seq_num)) {
        if (out_resulting_seq_num) {
            *out_resulting_seq_num = payload.clipboard_seq_num;
        }
        return true;
    }

    std::vector<uint8_t> restored_html;
    if (!plain_text_only && !payload.html_bytes.empty()) {
        restored_html = payload.html_bytes;
        HtmlFormatProcessor::RewriteStoredHtmlForClipboard(restored_html);
    }

    os::ScopedGlobalMem h_png;
    os::ScopedGlobalMem h_dib;
    os::ScopedGlobalMem h_unicode;
    os::ScopedGlobalMem h_html;
    os::ScopedGlobalMem h_rtf;
    os::ScopedGlobalMem h_hdrop;
    os::ScopedGlobalMem h_pref_drop_effect;
    bool use_delayed_dib = false;
    const UINT cf_pref_drop = ::RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);

    if (payload.kind == ClipPayloadKind::Files) {
        std::wstring joined = payload.plain_text;
        if (joined.empty() && !payload.file_paths.empty()) {
            for (size_t i = 0; i < payload.file_paths.size(); ++i) {
                if (i > 0) joined.push_back(L'\n');
                joined.append(payload.file_paths[i]);
            }
        }
        if (plain_text_only) {
            if (joined.empty()) {
                return false;
            }
            h_unicode = os::ScopedGlobalMem(os::CreateUnicodeTextGlobal(joined));
            if (!h_unicode) {
                return false;
            }
        } else {
            if (payload.file_paths.empty()) {
                return false;
            }
            h_hdrop = os::ScopedGlobalMem(os::CreateMultiFilesHDropGlobal(payload.file_paths));
            if (!h_hdrop) {
                return false;
            }
            if (cf_pref_drop != 0) {
                h_pref_drop_effect = os::ScopedGlobalMem(os::CreateDwordGlobal(DROPEFFECT_COPY));
            }
            if (!joined.empty()) {
                h_unicode = os::ScopedGlobalMem(os::CreateUnicodeTextGlobal(joined));
            }
        }
    } else if (payload.kind == ClipPayloadKind::Image) {
        if (plain_text_only) {
            return false;
        }
        const bool has_rich_source = !restored_html.empty() || !payload.rtf_bytes.empty();
        if (has_rich_source) {
            if (cf_rtf_ != 0 && !payload.rtf_bytes.empty()) {
                h_rtf = os::ScopedGlobalMem(os::CreateNullTerminatedBytesGlobal(payload.rtf_bytes));
            }
            if (cf_html_ != 0 && !restored_html.empty()) {
                h_html = os::ScopedGlobalMem(os::CreateNullTerminatedBytesGlobal(restored_html));
            }
        }

        if (!h_html && !h_rtf) {
            if (payload.png_bytes.empty()) {
                return false;
            }
            if (cf_png_ != 0) {
                h_png = os::ScopedGlobalMem(os::CreateGlobalBuffer(
                    payload.png_bytes.data(), payload.png_bytes.size(), false));
            }
            if (cf_png_ != 0 && h_png && hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
                use_delayed_dib = true;
            } else {
                ImageCodecWic local_codec;
                (void)local_codec.EnsureWicFactory();
                h_dib = os::ScopedGlobalMem(ImageCodecWic::DecodePngToDibGlobal(
                    payload.png_bytes.data(), payload.png_bytes.size(), local_codec.GetFactory()));
            }
        }

        if (!h_png && !h_dib && !use_delayed_dib && !h_html && !h_rtf) {
            return false;
        }
    } else {
        if (payload.plain_text.empty() && restored_html.empty() && payload.rtf_bytes.empty()) {
            return false;
        }
        h_unicode = os::ScopedGlobalMem(os::CreateUnicodeTextGlobal(payload.plain_text));
        if (!h_unicode) {
            return false;
        }
        if (!plain_text_only && payload.kind == ClipPayloadKind::RichText) {
            if (cf_rtf_ != 0 && !payload.rtf_bytes.empty()) {
                h_rtf = os::ScopedGlobalMem(os::CreateNullTerminatedBytesGlobal(payload.rtf_bytes));
            }
            if (cf_html_ != 0 && !restored_html.empty()) {
                h_html = os::ScopedGlobalMem(os::CreateNullTerminatedBytesGlobal(restored_html));
            }
        }
    }

    os::ScopedGlobalMem h_exclude;
    if (cf_exclude_history_ != 0) {
        h_exclude = os::ScopedGlobalMem(os::CreateDwordGlobal(1U));
    }

    ScopedAtomicBoolReset self_guard(is_self_injecting_);

    const HWND effective_owner = (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE)
                                     ? hwnd_
                                     : owner_hwnd;
    os::ScopedClipboard clip = os::ScopedClipboard::Open(effective_owner, 5, 10);
    if (!clip.IsOpen()) {
        return false;
    }

    if (expected_foreground_target != nullptr && ::GetForegroundWindow() != expected_foreground_target) {
        return false;
    }

    if (!::EmptyClipboard()) {
        return false;
    }
    ClearDelayedDibPngBytes();

    bool wrote_any = false;
    if (payload.kind == ClipPayloadKind::Files) {
        if (!plain_text_only && h_hdrop && os::SetClipboardGlobalData(CF_HDROP, h_hdrop)) {
            wrote_any = true;
            if (cf_pref_drop != 0 && h_pref_drop_effect) {
                (void)os::SetClipboardGlobalData(cf_pref_drop, h_pref_drop_effect);
            }
        }
        if (h_unicode && os::SetClipboardGlobalData(CF_UNICODETEXT, h_unicode)) {
            wrote_any = true;
        }
    } else if (payload.kind == ClipPayloadKind::Image) {
        if (!plain_text_only) {
            if (cf_rtf_ != 0 && h_rtf && os::SetClipboardGlobalData(cf_rtf_, h_rtf)) wrote_any = true;
            if (cf_html_ != 0 && h_html && os::SetClipboardGlobalData(cf_html_, h_html)) wrote_any = true;
        }
        if (cf_png_ != 0 && h_png && os::SetClipboardGlobalData(cf_png_, h_png)) wrote_any = true;
        if (use_delayed_dib) {
            StoreDelayedDibPngSize(payload.png_bytes.size());
            ::SetLastError(ERROR_SUCCESS);
            const HANDLE delayed_handle = ::SetClipboardData(CF_DIB, nullptr);
            const bool dib_delayed_ok =
                (delayed_handle != nullptr) || (::GetLastError() == ERROR_SUCCESS);
            if (dib_delayed_ok) {
                wrote_any = true;
            } else {
                ClearDelayedDibPngBytes();
            }
        } else if (h_dib && os::SetClipboardGlobalData(CF_DIB, h_dib)) {
            wrote_any = true;
        }
    } else {
        if (!plain_text_only && payload.kind == ClipPayloadKind::RichText) {
            if (cf_rtf_ != 0 && h_rtf && os::SetClipboardGlobalData(cf_rtf_, h_rtf)) wrote_any = true;
            if (cf_html_ != 0 && h_html && os::SetClipboardGlobalData(cf_html_, h_html)) wrote_any = true;
        }
        if (h_unicode && os::SetClipboardGlobalData(CF_UNICODETEXT, h_unicode)) wrote_any = true;
    }

    if (wrote_any && cf_exclude_history_ != 0 && h_exclude) {
        (void)os::SetClipboardGlobalData(cf_exclude_history_, h_exclude);
    }

    clip.CloseNow();

    const DWORD post_seq = ::GetClipboardSequenceNumber();
    if (post_seq != 0) {
        last_self_seq_num_.store(post_seq, std::memory_order_release);
    }
    if (out_resulting_seq_num) {
        *out_resulting_seq_num = post_seq;
    }

    return wrote_any;
}

} // namespace liteshell::plugins::clipboard
