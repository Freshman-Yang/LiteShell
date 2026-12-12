#include "os/pch.h"

#include "common/Constants.h"
#include "common/I18n.h"
#include "common/Logger.h"
#include "common/WorkerProtocol.h"
#include "os/services/GpuEncoderDiscovery.h"
#include "os/services/OcrModelManager.h"
#include "plugins/screen_capture/ocr/PpOcrEngine.h"
#include "plugins/screen_capture/record/MediaOutputMuxer.h"
#include "plugins/screen_capture/record/WasapiAudioCapturer.h"
#include "plugins/screen_capture/record/WgcVideoCapturer.h"

#include <dbghelp.h>
#include <shellapi.h>
#include <winrt/base.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace liteshell;
using namespace liteshell::worker;
using namespace liteshell::plugins::screen_capture;

void LockWorkingDirectoryToSystem32() noexcept {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (len > 0 && len < std::size(sys_dir)) {
        ::SetCurrentDirectoryW(sys_dir);
    }
}

LONG WINAPI WorkerUnhandledExceptionFilter(EXCEPTION_POINTERS* ex_info) noexcept {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const DWORD pid = ::GetCurrentProcessId();
    const DWORD ex_code = (ex_info != nullptr && ex_info->ExceptionRecord != nullptr)
                              ? ex_info->ExceptionRecord->ExceptionCode
                              : 0xC0000005u;

    BOOL dumped = FALSE;
    const wchar_t* dumps_dir = Logger::GetCachedCrashDumpsDirectory();
    if (dumps_dir != nullptr && dumps_dir[0] != L'\0') {
        wchar_t dump_path[1280]{};
        const int path_len = ::swprintf_s(
            dump_path,
            L"%ls\\LiteShell.Worker_%04u%02u%02u_%02u%02u%02u_pid%lu_0x%08lX.dmp",
            dumps_dir,
            st.wYear,
            st.wMonth,
            st.wDay,
            st.wHour,
            st.wMinute,
            st.wSecond,
            pid,
            ex_code);

        if (path_len > 0) {
            HANDLE hFile = ::CreateFileW(
                dump_path,
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                HMODULE hDbgHelp =
                    ::LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (hDbgHelp != nullptr) {
                    using MiniDumpWriteDumpFn = BOOL(WINAPI*)(
                        HANDLE,
                        DWORD,
                        HANDLE,
                        MINIDUMP_TYPE,
                        PMINIDUMP_EXCEPTION_INFORMATION,
                        PMINIDUMP_USER_STREAM_INFORMATION,
                        PMINIDUMP_CALLBACK_INFORMATION);
                    const auto write_dump = reinterpret_cast<MiniDumpWriteDumpFn>(
                        ::GetProcAddress(hDbgHelp, "MiniDumpWriteDump"));
                    if (write_dump != nullptr) {
                        MINIDUMP_EXCEPTION_INFORMATION mei{};
                        mei.ThreadId = ::GetCurrentThreadId();
                        mei.ExceptionPointers = ex_info;
                        mei.ClientPointers = FALSE;
                        dumped = write_dump(
                            ::GetCurrentProcess(),
                            pid,
                            hFile,
                            static_cast<MINIDUMP_TYPE>(
                                MiniDumpWithDataSegs | MiniDumpWithHandleData |
                                MiniDumpWithUnloadedModules | MiniDumpWithThreadInfo),
                            &mei,
                            nullptr,
                            nullptr);
                    }
                    ::FreeLibrary(hDbgHelp);
                }
                ::CloseHandle(hFile);

                if (dumped == FALSE) {
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    if (::GetFileAttributesExW(dump_path, GetFileExInfoStandard, &fad) &&
                        fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0) {
                        (void)::DeleteFileW(dump_path);
                    }
                }
            }
        }
    }

    char summary[256]{};
    const int n = std::snprintf(
        summary,
        sizeof(summary),
        "Worker unhandled SEH exception 0x%08lX (pid=%lu, minidump=%s)",
        ex_code,
        pid,
        dumped ? "ok" : "failed");
    if (n > 0) {
        Logger::Instance().WriteCrashSummaryBestEffort(
            std::string_view(summary, static_cast<size_t>(n)));
    }

    ::TerminateProcess(::GetCurrentProcess(), ex_code);
    return EXCEPTION_EXECUTE_HANDLER;
}

[[nodiscard]] bool ParseHandleArg(
    std::wstring_view arg,
    std::wstring_view prefix,
    HANDLE& out_handle) noexcept {
    if (arg.size() <= prefix.size() || arg.substr(0, prefix.size()) != prefix) {
        return false;
    }
    const std::wstring val_str(arg.substr(prefix.size()));
    wchar_t* end_ptr = nullptr;
    const uint64_t raw = ::_wcstoui64(val_str.c_str(), &end_ptr, 10);
    if (end_ptr == nullptr || *end_ptr != L'\0' || raw == 0) {
        return false;
    }
    out_handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(raw));
    return true;
}

[[nodiscard]] bool ReadAudioConfig(ByteReader& r, AudioCaptureConfig& cfg) {
    uint8_t en_mic = 0;
    uint8_t en_desk = 0;
    uint8_t scope = 0;
    uint32_t app_count = 0;
    if (!r.ReadU8(en_mic) ||
        !r.ReadWString(cfg.microphone_device_id) ||
        !r.ReadU8(en_desk) ||
        !r.ReadU8(scope) ||
        !r.ReadU32(app_count) ||
        app_count > 128u) {
        return false;
    }
    cfg.enable_microphone = (en_mic != 0);
    cfg.enable_desktop_audio = (en_desk != 0);
    cfg.desktop_scope = (scope == static_cast<uint8_t>(DesktopAudioScope::SelectedApps))
                            ? DesktopAudioScope::SelectedApps
                            : DesktopAudioScope::SystemAll;
    cfg.selected_apps.clear();
    cfg.selected_apps.reserve(app_count);
    for (uint32_t i = 0; i < app_count; ++i) {
        AudioAppCandidate app{};
        uint8_t is_active = 0;
        if (!r.ReadU32(app.pid) ||
            !r.ReadWString(app.display_name) ||
            !r.ReadWString(app.window_title) ||
            !r.ReadU8(is_active)) {
            return false;
        }
        app.is_active_now = (is_active != 0);
        cfg.selected_apps.push_back(std::move(app));
    }
    return true;
}

// ============================================================================
// Mode 1: --probe-ocr
// ============================================================================
int RunProbeOcrMode(HANDLE in_pipe, HANDLE out_pipe) {
    WorkerMessageType msg_type{};
    std::vector<uint8_t> req_bytes;
    if (!ReadWorkerFrame(in_pipe, msg_type, req_bytes) ||
        msg_type != WorkerMessageType::ProbeOcrRequest) {
        return 2;
    }

    ByteReader r(req_bytes);
    std::wstring custom_ort_dll;
    if (!r.ReadWString(custom_ort_dll)) {
        return 3;
    }

    os::OcrModelPaths paths{};
    paths.custom_ort_dll = std::move(custom_ort_dll);
    const bool available = os::OcrModelManager::ProbeRuntimeInProcess(paths);

    ByteWriter w;
    w.WriteU8(available ? 1u : 0u);
    return WriteWorkerFrame(out_pipe, WorkerMessageType::ProbeOcrResponse, w.Data()) ? 0 : 4;
}

// ============================================================================
// Mode 2: --probe-encoders
// ============================================================================
int RunProbeEncodersMode(HANDLE out_pipe) {
    const auto adapters = os::EnumerateEncodingGpuAdaptersInProcess(true);
    const bool has_sw_hevc = os::HasSoftwareHevcEncoderInProcess();

    ByteWriter w;
    w.Reserve(256 + adapters.size() * 192);
    w.WriteU8(has_sw_hevc ? 1u : 0u);
    w.WriteU32(static_cast<uint32_t>(adapters.size()));
    for (const auto& gpu : adapters) {
        w.WriteString(gpu.id);
        w.WriteWString(gpu.name);
        w.WriteU32(gpu.vendor_id);
        w.WriteU32(gpu.device_id);
        w.WriteU32(gpu.subsys_id);
        w.WriteU32(gpu.revision);
        w.WriteU32(gpu.luid.LowPart);
        w.WriteI32(gpu.luid.HighPart);
        w.WriteU64(gpu.dedicated_vram_bytes);
        w.WriteU32(gpu.attached_outputs);
        w.WriteU8(gpu.supports_hw_h264 ? 1u : 0u);
        w.WriteU8(gpu.supports_hw_hevc ? 1u : 0u);
        w.WriteU8(gpu.supports_hw_av1 ? 1u : 0u);
    }

    return WriteWorkerFrame(out_pipe, WorkerMessageType::ProbeEncodersResponse, w.Data()) ? 0 : 5;
}

// ============================================================================
// Mode 3: --ocr
// ============================================================================
int RunOcrMode(HANDLE in_pipe, HANDLE out_pipe, HANDLE shm_handle) {
    if (shm_handle == nullptr || shm_handle == INVALID_HANDLE_VALUE) {
        return 10;
    }

    WorkerMessageType msg_type{};
    std::vector<uint8_t> req_bytes;
    if (!ReadWorkerFrame(in_pipe, msg_type, req_bytes) ||
        msg_type != WorkerMessageType::OcrRunRequest) {
        return 11;
    }

    ByteReader r(req_bytes);
    uint8_t lang_u8 = 0;
    int32_t width_px = 0;
    int32_t height_px = 0;
    uint32_t stride_bytes = 0;
    uint64_t pixel_bytes = 0;
    RectI sel_local{};
    std::wstring det_model;
    std::wstring rec_model;
    std::wstring dict_file;
    std::wstring custom_ort_dll;

    if (!r.ReadU8(lang_u8) ||
        !r.ReadI32(width_px) ||
        !r.ReadI32(height_px) ||
        !r.ReadU32(stride_bytes) ||
        !r.ReadU64(pixel_bytes) ||
        !r.ReadI32(sel_local.left) ||
        !r.ReadI32(sel_local.top) ||
        !r.ReadI32(sel_local.right) ||
        !r.ReadI32(sel_local.bottom) ||
        !r.ReadWString(det_model) ||
        !r.ReadWString(rec_model) ||
        !r.ReadWString(dict_file) ||
        !r.ReadWString(custom_ort_dll)) {
        return 12;
    }

    I18n::SetLanguage(static_cast<Language>(lang_u8));

    constexpr uint64_t kMaxShmBytes = 256ULL * 1024ULL * 1024ULL;
    if (width_px <= 0 || height_px <= 0 ||
        stride_bytes < static_cast<uint32_t>(width_px) * 4u ||
        pixel_bytes == 0 ||
        pixel_bytes > kMaxShmBytes ||
        pixel_bytes < static_cast<uint64_t>(stride_bytes) * static_cast<uint64_t>(height_px)) {
        return 13;
    }

    const void* mapped = ::MapViewOfFile(shm_handle, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(pixel_bytes));
    if (mapped == nullptr) {
        return 14;
    }

    CpuDesktopSnapshot cropped{};
    cropped.width = static_cast<uint32_t>(width_px);
    cropped.height = static_cast<uint32_t>(height_px);
    cropped.stride = stride_bytes;
    cropped.pixels_pbgra.resize(static_cast<size_t>(pixel_bytes));
    std::memcpy(cropped.pixels_pbgra.data(), mapped, static_cast<size_t>(pixel_bytes));
    ::UnmapViewOfFile(mapped);

    os::OcrModelPaths paths{};
    paths.det_model = std::move(det_model);
    paths.rec_model = std::move(rec_model);
    paths.dict_file = std::move(dict_file);
    paths.custom_ort_dll = std::move(custom_ort_dll);

    std::atomic<bool> alive_flag{true};
    std::vector<PpOcrTextBox> boxes;
    const bool ok = RunPpOcrOnSnapshotWithPaths(paths, cropped, sel_local, alive_flag, boxes);

    ByteWriter w;
    w.WriteU8(ok ? 1u : 0u);
    w.WriteU32(ok ? static_cast<uint32_t>(boxes.size()) : 0u);
    if (ok) {
        for (const auto& box : boxes) {
            w.WriteF32(box.box_local_px.left);
            w.WriteF32(box.box_local_px.top);
            w.WriteF32(box.box_local_px.right);
            w.WriteF32(box.box_local_px.bottom);
            w.WriteWString(box.text);
            w.WriteF32(box.confidence);
            w.WriteU32(static_cast<uint32_t>(box.glyphs.size()));
            for (const auto& g : box.glyphs) {
                w.WriteWString(g.text);
                w.WriteF32(g.box_local_px.left);
                w.WriteF32(g.box_local_px.top);
                w.WriteF32(g.box_local_px.right);
                w.WriteF32(g.box_local_px.bottom);
            }
        }
    }

    return WriteWorkerFrame(out_pipe, WorkerMessageType::OcrRunResponse, w.Data()) ? 0 : 15;
}

// ============================================================================
// Mode 4: --record (Full zero-copy WGC/DXGI + WASAPI + MediaOutputMuxer pipeline)
// ============================================================================
int RunRecordMode(HANDLE in_pipe, HANDLE out_pipe) {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    std::mutex out_mutex;
    auto send_out = [&](WorkerMessageType type, const std::vector<uint8_t>& payload = {}) noexcept -> bool {
        std::scoped_lock lock(out_mutex);
        return WriteWorkerFrame(out_pipe, type, payload);
    };

    WorkerMessageType msg_type{};
    std::vector<uint8_t> req_bytes;
    if (!ReadWorkerFrame(in_pipe, msg_type, req_bytes) ||
        msg_type != WorkerMessageType::RecordStartRequest) {
        return 20;
    }

    ByteReader r(req_bytes);
    uint8_t lang_u8 = 0;
    uint8_t shape_u8 = 0;
    uint64_t hwnd_u64 = 0;
    uint64_t hmon_u64 = 0;
    RectI sel_rect{};
    uint32_t record_fps = 60;
    std::string video_quality;
    std::string encoder_mode;
    std::string video_codec;
    std::string preferred_gpu_id;
    std::wstring custom_save_dir;
    AudioCaptureConfig initial_audio_cfg{};

    if (!r.ReadU8(lang_u8) ||
        !r.ReadU8(shape_u8) ||
        !r.ReadU64(hwnd_u64) ||
        !r.ReadU64(hmon_u64) ||
        !r.ReadI32(sel_rect.left) ||
        !r.ReadI32(sel_rect.top) ||
        !r.ReadI32(sel_rect.right) ||
        !r.ReadI32(sel_rect.bottom) ||
        !r.ReadU32(record_fps) ||
        !r.ReadString(video_quality) ||
        !r.ReadString(encoder_mode) ||
        !r.ReadString(video_codec) ||
        !r.ReadString(preferred_gpu_id) ||
        !r.ReadWString(custom_save_dir) ||
        !ReadAudioConfig(r, initial_audio_cfg)) {
        return 21;
    }

    I18n::SetLanguage(static_cast<Language>(lang_u8));

    const auto shape = static_cast<SelectionShape>(shape_u8);
    const bool is_audio_only = (shape == SelectionShape::AudioOnly);
    const bool is_sw_encoder = (encoder_mode == "software");
    const uint32_t effective_record_fps = is_sw_encoder
        ? ((record_fps <= 45u) ? 30u : 60u)
        : ((record_fps <= 45u) ? 30u : ((record_fps <= 90u) ? 60u : 120u));

    auto clock = std::make_shared<CaptureClock>();
    std::unique_ptr<WgcVideoCapturer> video_capturer;
    std::unique_ptr<WasapiAudioCapturer> audio_capturer;
    std::unique_ptr<MediaOutputMuxer> muxer;

    auto stop_pipeline = [&]() noexcept {
        if (video_capturer != nullptr) {
            video_capturer->Stop();
        }
        if (audio_capturer != nullptr) {
            audio_capturer->Stop();
            audio_capturer.reset();
        }
        if (muxer != nullptr) {
            muxer->Finalize();
            muxer.reset();
        }
        if (video_capturer != nullptr) {
            video_capturer->ReleaseDevice();
            video_capturer.reset();
        }
    };

    auto fail_start = [&]() -> int {
        stop_pipeline();
        ByteWriter w;
        w.WriteU8(0u);
        w.WriteWString(L"");
        (void)send_out(WorkerMessageType::RecordStartResponse, w.Data());
        return 0;
    };

    if (is_audio_only && !initial_audio_cfg.HasAnySource()) {
        return fail_start();
    }

    // 1. Prepare WGC / DXGI video capturer
    if (!is_audio_only) {
        video_capturer = std::make_unique<WgcVideoCapturer>();
        VideoCaptureConfig vcfg{};
        vcfg.shape = shape;
        vcfg.target_window = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd_u64));
        vcfg.target_monitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(hmon_u64));
        vcfg.selection_rect_px = sel_rect;
        vcfg.target_fps = effective_record_fps;
        if (!video_capturer->Prepare(vcfg)) {
            return fail_start();
        }
    }

    // 2. Prepare WASAPI dynamic audio capturer
    audio_capturer = std::make_unique<WasapiAudioCapturer>();
    if (!audio_capturer->Prepare(initial_audio_cfg)) {
        return fail_start();
    }
    if (is_audio_only && audio_capturer->GetActiveClientCount() == 0) {
        return fail_start();
    }

    // 3. Initialize output MP4/WAV muxer sharing the capturer's D3D11 device (zero-copy GPU encode)
    muxer = std::make_unique<MediaOutputMuxer>();
    MediaMuxerConfig mux_cfg{};
    mux_cfg.is_audio_only = is_audio_only;
    mux_cfg.video_width = is_audio_only ? 0u : video_capturer->GetOutputWidth();
    mux_cfg.video_height = is_audio_only ? 0u : video_capturer->GetOutputHeight();
    mux_cfg.video_fps = effective_record_fps;
    mux_cfg.video_quality = video_quality;
    mux_cfg.encoder_mode = encoder_mode;
    mux_cfg.video_codec = video_codec;
    mux_cfg.preferred_gpu_id = preferred_gpu_id;
    mux_cfg.custom_save_dir = custom_save_dir;
    mux_cfg.has_audio = true;
    mux_cfg.d3d_device = is_audio_only ? nullptr : video_capturer->GetD3DDevice();

    if (!muxer->Initialize(mux_cfg)) {
        return fail_start();
    }

    // 4. Lock t = 00:00 on shared QPC clock and start audio + video producers
    clock->Start();
    MediaOutputMuxer* raw_muxer = muxer.get();

    if (audio_capturer != nullptr) {
        if (!audio_capturer->Start(
                clock,
                [raw_muxer](
                    std::span<const float> mixed_stereo,
                    std::span<const UnmixedAudioTrackView> unmixed_tracks,
                    int64_t timestamp_hns,
                    int64_t duration_hns) {
                    (void)raw_muxer->WriteAudioChunk(
                        mixed_stereo, unmixed_tracks, timestamp_hns, duration_hns);
                })) {
            return fail_start();
        }
    }

    std::atomic<bool> target_closed_sent{false};
    if (video_capturer != nullptr) {
        WgcVideoCapturer::GpuFrameCallback gpu_cb;
        if (raw_muxer->IsZeroCopyGpuInputSupported()) {
            gpu_cb = [raw_muxer](
                         ID3D11Texture2D* bgra_tex,
                         int64_t timestamp_hns,
                         int64_t duration_hns) {
                (void)raw_muxer->WriteVideoFrameTexture(
                    bgra_tex, timestamp_hns, duration_hns);
            };
        }

        if (!video_capturer->Start(
                clock,
                [raw_muxer](
                    const uint8_t* bgra_pixels,
                    uint32_t /*width*/,
                    uint32_t /*height*/,
                    uint32_t stride,
                    int64_t timestamp_hns,
                    int64_t duration_hns) {
                    (void)raw_muxer->WriteVideoFrame(
                        bgra_pixels, stride, timestamp_hns, duration_hns);
                },
                [&]() {
                    bool expected = false;
                    if (target_closed_sent.compare_exchange_strong(
                            expected, true, std::memory_order_acq_rel)) {
                        (void)send_out(WorkerMessageType::RecordEventTargetClosed);
                    }
                },
                std::move(gpu_cb))) {
            return fail_start();
        }
    }

    // Acknowledge start to Host
    {
        ByteWriter w;
        w.WriteU8(1u);
        w.WriteWString(muxer->GetPrimaryOutputPath().wstring());
        if (!send_out(WorkerMessageType::RecordStartResponse, w.Data())) {
            stop_pipeline();
            return 22;
        }
    }

    // 5. Command loop until RecordStopRequest or Host pipe EOF
    for (;;) {
        WorkerMessageType cmd_type{};
        std::vector<uint8_t> cmd_payload;
        if (!ReadWorkerFrame(in_pipe, cmd_type, cmd_payload)) {
            break;
        }

        if (cmd_type == WorkerMessageType::RecordUpdateAudio) {
            ByteReader cr(cmd_payload);
            AudioCaptureConfig updated_cfg{};
            if (ReadAudioConfig(cr, updated_cfg) && audio_capturer != nullptr) {
                audio_capturer->UpdateConfig(updated_cfg);
            }
        } else if (cmd_type == WorkerMessageType::RecordSetPaused) {
            ByteReader cr(cmd_payload);
            uint8_t paused_u8 = 0;
            if (cr.ReadU8(paused_u8)) {
                const bool paused = (paused_u8 != 0);
                if (paused) {
                    clock->SetPaused(true);
                    if (video_capturer != nullptr) {
                        video_capturer->SetPaused(true);
                    }
                    if (audio_capturer != nullptr) {
                        audio_capturer->SetPaused(true);
                    }
                } else {
                    clock->SetPaused(false);
                    if (audio_capturer != nullptr) {
                        audio_capturer->SetPaused(false);
                    }
                    if (video_capturer != nullptr) {
                        video_capturer->SetPaused(false);
                    }
                }
            }
        } else if (cmd_type == WorkerMessageType::RecordStopRequest) {
            break;
        }
    }

    stop_pipeline();
    (void)send_out(WorkerMessageType::RecordStoppedAck);
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    Logger::PrepareCrashDumpsDirectory(kMaxRetainedMiniDumps);
    ::SetUnhandledExceptionFilter(&WorkerUnhandledExceptionFilter);
    LockWorkingDirectoryToSystem32();

    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr || argc < 2) {
        if (argv != nullptr) {
            ::LocalFree(argv);
        }
        return 1;
    }

    enum class Mode { None, ProbeOcr, ProbeEncoders, Ocr, Record };
    Mode mode = Mode::None;
    HANDLE in_pipe = nullptr;
    HANDLE out_pipe = nullptr;
    HANDLE shm_handle = nullptr;

    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg = argv[i];
        if (arg == L"--probe-ocr") {
            mode = Mode::ProbeOcr;
        } else if (arg == L"--probe-encoders") {
            mode = Mode::ProbeEncoders;
        } else if (arg == L"--ocr") {
            mode = Mode::Ocr;
        } else if (arg == L"--record") {
            mode = Mode::Record;
        } else if (ParseHandleArg(arg, L"--in-pipe=", in_pipe)) {
        } else if (ParseHandleArg(arg, L"--out-pipe=", out_pipe)) {
        } else if (ParseHandleArg(arg, L"--shm=", shm_handle)) {
        }
    }
    ::LocalFree(argv);

    if (mode == Mode::None || in_pipe == nullptr || out_pipe == nullptr) {
        return 1;
    }

    const bool enable_worker_log = (mode == Mode::Ocr || mode == Mode::Record);
    if (enable_worker_log) {
        Logger::Instance().Initialize(
            L"Worker",
            kWorkerLogFileName,
            kMaxWorkerLogBytes,
            Logger::ReadConfiguredLogLevelFromDisk());
    }

    int rc = 1;
    try {
        switch (mode) {
            case Mode::ProbeOcr:
                rc = RunProbeOcrMode(in_pipe, out_pipe);
                break;
            case Mode::ProbeEncoders:
                rc = RunProbeEncodersMode(out_pipe);
                break;
            case Mode::Ocr:
                rc = RunOcrMode(in_pipe, out_pipe, shm_handle);
                break;
            case Mode::Record:
                rc = RunRecordMode(in_pipe, out_pipe);
                break;
            default:
                rc = 1;
                break;
        }
    } catch (...) {
        rc = 99;
    }

    if (enable_worker_log) {
        Logger::Instance().Shutdown();
    }

    if (shm_handle != nullptr && shm_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(shm_handle);
    }
    ::CloseHandle(in_pipe);
    ::CloseHandle(out_pipe);
    return rc;
}
