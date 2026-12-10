#pragma once

#include "os/services/OcrModelManager.h"
#include "plugins/screen_capture/common/CaptureTypes.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace liteshell::plugins::screen_capture {

struct PpOcrGlyphSpan {
    std::wstring text;
    RectF box_local_px{};
};

struct PpOcrTextBox {
    RectF box_local_px{};
    std::wstring text;
    float confidence{0.0f};
    std::vector<PpOcrGlyphSpan> glyphs;
};

// Runs local PP-OCRv5 mobile (DBNet detection + CTC recognition) via ONNX Runtime.
// In LiteShell.Host.exe this delegates to an ephemeral LiteShell.Worker.exe --ocr child process
// so ORT crashes/leaks cannot affect the shell and idle memory stays zero.
// Returns false if runtime/models are unavailable or inference failed (caller
// should fall back to system WinRT OCR).
[[nodiscard]] bool RunPpOcrOnSnapshot(
    const CpuDesktopSnapshot& cropped,
    const RectI& selection_local_px,
    const std::atomic<bool>& alive_flag,
    std::vector<PpOcrTextBox>& out_boxes);

// In-process implementation invoked exclusively inside LiteShell.Worker.exe --ocr.
[[nodiscard]] bool RunPpOcrOnSnapshotWithPaths(
    const os::OcrModelPaths& paths,
    const CpuDesktopSnapshot& cropped,
    const RectI& selection_local_px,
    const std::atomic<bool>& alive_flag,
    std::vector<PpOcrTextBox>& out_boxes);

} // namespace liteshell::plugins::screen_capture
