#include "os/pch.h"
#include "plugins/screen_capture/ocr/PpOcrEngine.h"

#include "common/I18n.h"
#include "common/Logger.h"
#include "common/WorkerProtocol.h"
#include "os/services/OcrModelManager.h"
#include "os/system/WorkerProcess.h"

#include <cstring>
#include <vector>

namespace liteshell::plugins::screen_capture {

bool RunPpOcrOnSnapshot(
    const CpuDesktopSnapshot& cropped,
    const RectI& selection_local_px,
    const std::atomic<bool>& alive_flag,
    std::vector<PpOcrTextBox>& out_boxes) {
    out_boxes.clear();
    if (!cropped.IsValid() || !alive_flag.load(std::memory_order_acquire)) {
        return false;
    }

    auto& mgr = os::OcrModelManager::Instance();
    if (!mgr.IsReady()) {
        return false;
    }
    if (!alive_flag.load(std::memory_order_acquire)) {
        return false;
    }

    const os::OcrModelPaths paths = mgr.ResolvePaths();
    const uint64_t pixel_bytes = cropped.pixels_pbgra.size();
    if (pixel_bytes == 0 || pixel_bytes > (256ULL * 1024ULL * 1024ULL)) {
        return false;
    }

    // 1. Copy cropped BGRA pixels into an anonymous inheritable shared-memory section.
    SECURITY_ATTRIBUTES shm_sa{};
    shm_sa.nLength = sizeof(shm_sa);
    shm_sa.bInheritHandle = TRUE;

    const DWORD hi = static_cast<DWORD>((pixel_bytes >> 32u) & 0xFFFFFFFFu);
    const DWORD lo = static_cast<DWORD>(pixel_bytes & 0xFFFFFFFFu);
    HANDLE shm = ::CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        &shm_sa,
        PAGE_READWRITE,
        hi,
        lo,
        nullptr);
    if (shm == nullptr) {
        return false;
    }

    void* view = ::MapViewOfFile(shm, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(pixel_bytes));
    if (view == nullptr) {
        ::CloseHandle(shm);
        return false;
    }
    std::memcpy(view, cropped.pixels_pbgra.data(), static_cast<size_t>(pixel_bytes));
    ::UnmapViewOfFile(view);

    // 2. Launch ephemeral LiteShell.Worker.exe --ocr under a KILL_ON_JOB_CLOSE Job Object.
    os::WorkerProcess worker;
    const bool launched = worker.Launch(L"--ocr", shm, L"--shm");
    ::CloseHandle(shm);
    if (!launched) {
        return false;
    }

    worker::ByteWriter w;
    w.Reserve(512);
    w.WriteU8(static_cast<uint8_t>(I18n::GetLanguage()));
    w.WriteI32(static_cast<int32_t>(cropped.width));
    w.WriteI32(static_cast<int32_t>(cropped.height));
    w.WriteU32(cropped.stride);
    w.WriteU64(pixel_bytes);
    w.WriteI32(selection_local_px.left);
    w.WriteI32(selection_local_px.top);
    w.WriteI32(selection_local_px.right);
    w.WriteI32(selection_local_px.bottom);
    w.WriteWString(paths.det_model.wstring());
    w.WriteWString(paths.rec_model.wstring());
    w.WriteWString(paths.dict_file.wstring());
    w.WriteWString(paths.custom_ort_dll.wstring());

    if (!worker.SendFrame(worker::WorkerMessageType::OcrRunRequest, w.Data())) {
        worker.Terminate();
        return false;
    }
    worker.CloseWritePipe();

    // 3. Wait for inference result with bounded timeout & instant cancellation support.
    worker::WorkerMessageType resp_type{};
    std::vector<uint8_t> resp_payload;
    constexpr uint32_t kOcrWorkerTimeoutMs = 25000u;
    if (!worker.ReadFrameWithTimeout(resp_type, resp_payload, kOcrWorkerTimeoutMs, &alive_flag) ||
        resp_type != worker::WorkerMessageType::OcrRunResponse) {
        LS_LOG_WARN(
            "PpOcrWorkerClient",
            "OCR worker failed, crashed, timed out, or was cancelled; falling back to system OCR");
        worker.Terminate();
        return false;
    }

    (void)worker.WaitAndShutdown(1000u);
    if (!alive_flag.load(std::memory_order_acquire)) {
        return false;
    }

    worker::ByteReader r(resp_payload);
    uint8_t ok = 0;
    uint32_t box_count = 0;
    if (!r.ReadU8(ok) || ok == 0 || !r.ReadU32(box_count) || box_count > 4096u) {
        return false;
    }

    std::vector<PpOcrTextBox> boxes;
    boxes.reserve(box_count);
    for (uint32_t i = 0; i < box_count; ++i) {
        PpOcrTextBox box{};
        uint32_t glyph_count = 0;
        if (!r.ReadF32(box.box_local_px.left) ||
            !r.ReadF32(box.box_local_px.top) ||
            !r.ReadF32(box.box_local_px.right) ||
            !r.ReadF32(box.box_local_px.bottom) ||
            !r.ReadWString(box.text) ||
            !r.ReadF32(box.confidence) ||
            !r.ReadU32(glyph_count) ||
            glyph_count > 4096u) {
            return false;
        }
        box.glyphs.reserve(glyph_count);
        for (uint32_t j = 0; j < glyph_count; ++j) {
            PpOcrGlyphSpan g{};
            if (!r.ReadWString(g.text) ||
                !r.ReadF32(g.box_local_px.left) ||
                !r.ReadF32(g.box_local_px.top) ||
                !r.ReadF32(g.box_local_px.right) ||
                !r.ReadF32(g.box_local_px.bottom)) {
                return false;
            }
            box.glyphs.push_back(std::move(g));
        }
        boxes.push_back(std::move(box));
    }

    out_boxes = std::move(boxes);
    return true;
}

} // namespace liteshell::plugins::screen_capture
