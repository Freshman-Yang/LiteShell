#pragma once

#include "os/pch.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace liteshell::os {

enum class OcrDownloadState : uint8_t {
    Idle = 0,
    Downloading,
    Verifying,
    Ready,
    Failed,
    Cancelled,
};

struct OcrModelPaths {
    std::filesystem::path root_dir;
    std::filesystem::path det_model;
    std::filesystem::path rec_model;
    std::filesystem::path dict_file;
    std::filesystem::path custom_ort_dll;
};

struct OcrDownloadSnapshot {
    OcrDownloadState state{OcrDownloadState::Idle};
    uint32_t current_file_index{0};
    uint32_t total_files{3};
    uint64_t bytes_downloaded{0};
    uint64_t bytes_total{0};
    float progress{0.0f};
    std::wstring current_file_name;
    std::wstring error_message;
};

// Manages on-demand download, SHA-256 verification, and cleanup of the optional
// PP-OCRv5 mobile ONNX model pack used by LiteShell's enhanced offline OCR.
class OcrModelManager final {
public:
    using ProgressCallback = std::function<void(const OcrDownloadSnapshot&)>;

    [[nodiscard]] static OcrModelManager& Instance();

    [[nodiscard]] OcrModelPaths ResolvePaths() const;

    // Checks whether ONNX Runtime (custom ocr\onnxruntime.dll or Win11 System32\onnxruntime.dll)
    // is present and exposes OrtApi v17. Delegates to an ephemeral LiteShell.Worker.exe --probe-ocr
    // child process so LiteShell.Host.exe never loads onnxruntime.dll in-process.
    [[nodiscard]] bool IsRuntimeAvailable() const noexcept;

    // Non-blocking cache read for UI threads (returns std::nullopt until IsRuntimeAvailable()
    // has completed at least once on a background thread).
    [[nodiscard]] std::optional<bool> GetCachedRuntimeAvailable() const noexcept;

    // Direct in-process probe invoked exclusively inside LiteShell.Worker.exe --probe-ocr.
    [[nodiscard]] static bool ProbeRuntimeInProcess(const OcrModelPaths& paths) noexcept;

    // Returns true iff all required PP-OCRv5 model/dict files exist and are non-empty.
    [[nodiscard]] bool AreModelsInstalled() const noexcept;

    // Returns true iff both ONNX Runtime and all PP-OCRv5 model files are ready.
    [[nodiscard]] bool IsReady() const noexcept;

    // Returns total on-disk bytes of currently installed model files (0 if none).
    [[nodiscard]] uint64_t QueryInstalledBytes() const noexcept;

    [[nodiscard]] OcrDownloadSnapshot GetSnapshot() const;

    // Starts downloading missing/corrupted model files in a background worker thread.
    // Returns false if a download is already running.
    bool StartDownload(ProgressCallback on_progress = {});

    void CancelDownload();

    // Deletes downloaded PP-OCRv5 model files (only when not actively downloading).
    bool DeleteModels() noexcept;

    // Replaces the active progress listener (safe to clear with nullptr on window destroy).
    void SetProgressCallback(ProgressCallback cb);

private:
    OcrModelManager() = default;
    ~OcrModelManager();

    OcrModelManager(const OcrModelManager&) = delete;
    OcrModelManager& operator=(const OcrModelManager&) = delete;

    void RunDownloadWorker();
    void PublishSnapshot(const OcrDownloadSnapshot& snap);

    mutable std::mutex mutex_;
    OcrDownloadSnapshot snapshot_{};
    ProgressCallback callback_;
    std::thread worker_;
    std::atomic<bool> cancel_requested_{false};
    std::atomic<bool> downloading_{false};
    mutable std::atomic<int> runtime_available_cache_{-1};
};

} // namespace liteshell::os
