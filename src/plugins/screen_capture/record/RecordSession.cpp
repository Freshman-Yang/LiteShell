#include "os/pch.h"
#include "plugins/screen_capture/record/RecordSession.h"

#include "common/I18n.h"
#include "common/Logger.h"
#include "common/WorkerProtocol.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "os/system/WorkerProcess.h"
#include "plugins/screen_capture/common/CaptureCommon.h"
#include "plugins/screen_capture/common/SelectionOverlayWindow.h"
#include "plugins/screen_capture/record/CaptureClock.h"
#include "plugins/screen_capture/record/RecordControlWindow.h"
#include "plugins/screen_capture/record/RecordTargetIndicatorWindow.h"
#include "plugins/screen_capture/record/WasapiAudioCapturer.h"

#include <atomic>
#include <mutex>
#include <thread>

namespace liteshell::plugins::screen_capture {

namespace {

struct SessionAsyncGuard {
    std::atomic<bool> alive{true};
};

void WriteAudioConfig(worker::ByteWriter& w, const AudioCaptureConfig& cfg) {
    w.WriteU8(cfg.enable_microphone ? 1u : 0u);
    w.WriteWString(cfg.microphone_device_id);
    w.WriteU8(cfg.enable_desktop_audio ? 1u : 0u);
    w.WriteU8(static_cast<uint8_t>(cfg.desktop_scope));
    const uint32_t app_count = static_cast<uint32_t>((std::min<size_t>)(cfg.selected_apps.size(), 128u));
    w.WriteU32(app_count);
    for (uint32_t i = 0; i < app_count; ++i) {
        const auto& app = cfg.selected_apps[i];
        w.WriteU32(app.pid);
        w.WriteWString(app.display_name);
        w.WriteWString(app.window_title);
        w.WriteU8(app.is_active_now ? 1u : 0u);
    }
}

class RecordSessionImpl final : public IRecordSession {
public:
    RecordSessionImpl(const ShellHostContext& ctx, SessionFinishedCallback on_finished)
        : ctx_(ctx),
          on_finished_(std::move(on_finished)),
          async_guard_(std::make_shared<SessionAsyncGuard>()),
          clock_(std::make_shared<CaptureClock>()) {}

    ~RecordSessionImpl() noexcept override {
        Cancel();
    }

    [[nodiscard]] bool StartOverlayPhase() {
        if (ctx_.renderEngine == nullptr || ctx_.brushFontCache == nullptr || ctx_.eventBus == nullptr) {
            return false;
        }

        // Capture visible window list and frozen virtual desktop BEFORE showing any overlay window.
        std::vector<WindowHitInfo> window_list = EnumerateVisibleWindowsSnapshot();
        auto frozen_snapshot = std::make_shared<CpuDesktopSnapshot>(
            CaptureVirtualDesktopSnapshot(ctx_.renderEngine));
        if (!frozen_snapshot->IsValid()) {
            return false;
        }

        theme_sub_ = ctx_.eventBus->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
            [this](const events::ThemeAndMaterialChangedEvent& ev) {
                if (!ev.materialChanged && !ev.uiPaletteChanged) {
                    return;
                }
                if (indicator_window_ != nullptr) {
                    indicator_window_->OnDeviceLostRecovered();
                }
                if (control_window_ != nullptr) {
                    control_window_->OnDeviceLostRecovered();
                }
            });

        overlay_ = std::make_unique<SelectionOverlayWindow>();
        auto guard = async_guard_;
        if (!overlay_->Start(
                ctx_,
                OverlayPurpose::RecordSelect,
                std::move(frozen_snapshot),
                std::move(window_list),
                [this, guard](SelectionResult result) {
                    if (!guard->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (result.accepted) {
                        in_control_or_recording_.store(true, std::memory_order_release);
                    }
                    // Defer overlay destruction to main thread queue so SelectionOverlayWindow's
                    // message handler unwinds cleanly before its instance is destroyed.
                    if (ctx_.eventBus != nullptr) {
                        ctx_.eventBus->PostCallbackToMainThread(
                            [this, guard, res = std::move(result)]() mutable {
                                if (!guard->alive.load(std::memory_order_acquire)) {
                                    return;
                                }
                                CompleteOverlayOnMainThread(std::move(res));
                            });
                    }
                })) {
            overlay_.reset();
            theme_sub_.Reset();
            return false;
        }

        return true;
    }

    void Cancel() noexcept override {
        async_guard_->alive.store(false, std::memory_order_release);
        theme_sub_.Reset();

        StopCapturePipeline(/*finalize_timeout_ms=*/3000u);

        if (indicator_window_ != nullptr) {
            indicator_window_->CloseIndicator();
            indicator_window_.reset();
        }
        if (control_window_ != nullptr) {
            control_window_->CloseControlBar();
            control_window_.reset();
        }
        if (overlay_ != nullptr) {
            overlay_->CloseOverlay();
            overlay_.reset();
        }

        in_control_or_recording_.store(false, std::memory_order_release);
    }

    void OnDeviceLostRecovered() override {
        if (overlay_ != nullptr) {
            overlay_->OnDeviceLostRecovered();
        }
        if (indicator_window_ != nullptr) {
            indicator_window_->OnDeviceLostRecovered();
        }
        if (control_window_ != nullptr) {
            control_window_->OnDeviceLostRecovered();
        }
    }

    [[nodiscard]] bool IsInControlOrRecordingPhase() const noexcept override {
        return in_control_or_recording_.load(std::memory_order_acquire);
    }

    void FocusControlBar() noexcept override {
        if (control_window_ != nullptr) {
            control_window_->FocusBar();
        }
    }

private:
    void CompleteOverlayOnMainThread(SelectionResult result) {
        if (overlay_ != nullptr) {
            overlay_->CloseOverlay();
            overlay_.reset();
        }

        if (!result.accepted ||
            (result.shape == SelectionShape::Window &&
             (result.target_window == nullptr || ::IsWindow(result.target_window) == FALSE))) {
            in_control_or_recording_.store(false, std::memory_order_release);
            NotifyFinishedOnce();
            return;
        }

        selection_ = std::move(result);
        in_control_or_recording_.store(true, std::memory_order_release);

        RecordControlCallbacks cbs{};
        cbs.on_start = [this](const AudioCaptureConfig& audio_cfg) {
            return BeginRecordingSession(audio_cfg);
        };
        cbs.on_audio_config_changed = [this](const AudioCaptureConfig& audio_cfg) {
            if (recording_active_) {
                SendAudioConfigUpdate(audio_cfg);
            }
        };
        cbs.on_pause_changed = [this](bool paused) {
            SetRecordingPaused(paused);
        };
        auto stop_guard = async_guard_;
        core::EventBus* stop_bus = ctx_.eventBus;
        auto defer_finish = [this, stop_guard, stop_bus]() {
            if (stop_bus != nullptr) {
                stop_bus->PostCallbackToMainThread([this, stop_guard]() {
                    if (stop_guard->alive.load(std::memory_order_acquire)) {
                        StopAndFinishSession();
                    }
                });
            } else {
                StopAndFinishSession();
            }
        };
        cbs.on_stop = defer_finish;
        cbs.on_cancel = defer_finish;

        control_window_ = std::make_unique<RecordControlWindow>();
        if (!control_window_->ShowReadyBar(ctx_, selection_, clock_, std::move(cbs))) {
            control_window_.reset();
            in_control_or_recording_.store(false, std::memory_order_release);
            NotifyFinishedOnce();
            return;
        }

        if (RecordTargetIndicatorWindow::ShouldShowForSelection(selection_)) {
            auto guard = async_guard_;
            core::EventBus* bus = ctx_.eventBus;
            indicator_window_ = std::make_unique<RecordTargetIndicatorWindow>();
            if (!indicator_window_->ShowIndicator(
                    ctx_,
                    selection_,
                    control_window_->GetHwnd(),
                    [this, guard, bus]() {
                        if (bus != nullptr) {
                            bus->PostCallbackToMainThread([this, guard]() {
                                if (guard->alive.load(std::memory_order_acquire) &&
                                    !recording_active_) {
                                    StopAndFinishSession();
                                }
                            });
                        }
                    })) {
                indicator_window_.reset();
            }

            if (control_window_ != nullptr && control_window_->IsValid()) {
                (void)::SetWindowPos(
                    control_window_->GetHwnd(),
                    HWND_TOPMOST,
                    0,
                    0,
                    0,
                    0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
    }

    [[nodiscard]] bool BeginRecordingSession(const AudioCaptureConfig& initial_audio_cfg) {
        if (recording_active_) {
            return true;
        }

        const bool is_audio_only = (selection_.shape == SelectionShape::AudioOnly);
        if (is_audio_only && !initial_audio_cfg.HasAnySource()) {
            return false;
        }

        ScreenCapturePluginConfig sc_cfg{};
        if (ctx_.configCenter != nullptr) {
            sc_cfg = ctx_.configCenter->GetConfig().screen_capture_plugin;
        }

        // Launch isolated LiteShell.Worker.exe --record so WGC/DXGI/WASAPI/MF hardware
        // encoders execute out-of-process with zero-copy GPU input and full crash isolation.
        if (!worker_.Launch(L"--record")) {
            LS_LOG_WARN("RecordSession", "Failed to launch LiteShell.Worker.exe --record");
            return false;
        }

        worker::ByteWriter w;
        w.Reserve(512);
        w.WriteU8(static_cast<uint8_t>(I18n::GetLanguage()));
        w.WriteU8(static_cast<uint8_t>(selection_.shape));
        w.WriteU64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(selection_.target_window)));
        w.WriteU64(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(selection_.target_monitor)));
        w.WriteI32(selection_.rect_px.left);
        w.WriteI32(selection_.rect_px.top);
        w.WriteI32(selection_.rect_px.right);
        w.WriteI32(selection_.rect_px.bottom);
        w.WriteU32(sc_cfg.record_fps);
        w.WriteString(sc_cfg.record_quality);
        w.WriteString(sc_cfg.record_encoder_mode);
        w.WriteString(sc_cfg.record_codec);
        w.WriteString(sc_cfg.record_gpu_id);
        w.WriteWString(sc_cfg.record_save_dir);
        WriteAudioConfig(w, initial_audio_cfg);

        {
            std::scoped_lock lock(worker_send_mutex_);
            if (!worker_.SendFrame(worker::WorkerMessageType::RecordStartRequest, w.Data())) {
                worker_.Terminate();
                return false;
            }
        }

        worker::WorkerMessageType resp_type{};
        std::vector<uint8_t> resp_payload;
        constexpr uint32_t kRecordStartTimeoutMs = 10000u;
        if (!worker_.ReadFrameWithTimeout(resp_type, resp_payload, kRecordStartTimeoutMs) ||
            resp_type != worker::WorkerMessageType::RecordStartResponse) {
            LS_LOG_WARN("RecordSession", "Recording worker failed or timed out during startup");
            worker_.Terminate();
            return false;
        }

        worker::ByteReader r(resp_payload);
        uint8_t started_ok = 0;
        std::wstring output_path;
        if (!r.ReadU8(started_ok) || started_ok == 0 || !r.ReadWString(output_path)) {
            (void)worker_.WaitAndShutdown(1000u);
            return false;
        }

        // Start local UI elapsed-time clock and monitor worker async events / unexpected crash.
        stop_requested_.store(false, std::memory_order_release);
        clock_->Start();

        auto guard = async_guard_;
        core::EventBus* bus = ctx_.eventBus;
        event_reader_thread_ = std::thread([this, guard, bus]() {
            for (;;) {
                worker::WorkerMessageType ev_type{};
                std::vector<uint8_t> ev_payload;
                if (!worker_.ReadFrame(ev_type, ev_payload)) {
                    if (!stop_requested_.load(std::memory_order_acquire)) {
                        LS_LOG_WARN(
                            "RecordSession",
                            "Recording worker exited unexpectedly; closing recording UI cleanly");
                        if (bus != nullptr) {
                            bus->PostCallbackToMainThread([this, guard]() {
                                if (guard->alive.load(std::memory_order_acquire)) {
                                    StopAndFinishSession();
                                }
                            });
                        }
                    }
                    break;
                }

                if (ev_type == worker::WorkerMessageType::RecordEventTargetClosed) {
                    if (bus != nullptr) {
                        bus->PostCallbackToMainThread([this, guard]() {
                            if (guard->alive.load(std::memory_order_acquire)) {
                                StopAndFinishSession();
                            }
                        });
                    }
                    break;
                }
                if (ev_type == worker::WorkerMessageType::RecordStoppedAck) {
                    break;
                }
            }
        });

        recording_active_ = true;
        if (indicator_window_ != nullptr) {
            indicator_window_->SetPhase(IndicatorPhase::Recording);
        }
        if (control_window_ != nullptr && control_window_->IsValid()) {
            (void)::SetWindowPos(
                control_window_->GetHwnd(),
                HWND_TOPMOST,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return true;
    }

    void SendAudioConfigUpdate(const AudioCaptureConfig& audio_cfg) noexcept {
        if (!worker_.IsLaunched()) {
            return;
        }
        try {
            worker::ByteWriter w;
            WriteAudioConfig(w, audio_cfg);
            std::scoped_lock lock(worker_send_mutex_);
            (void)worker_.SendFrame(worker::WorkerMessageType::RecordUpdateAudio, w.Data());
        } catch (...) {
        }
    }

    void SetRecordingPaused(bool paused) noexcept {
        if (!recording_active_ || clock_ == nullptr) {
            return;
        }
        clock_->SetPaused(paused);
        if (indicator_window_ != nullptr) {
            indicator_window_->SetPhase(paused ? IndicatorPhase::Paused : IndicatorPhase::Recording);
        }
        if (worker_.IsLaunched()) {
            const uint8_t flag = paused ? 1u : 0u;
            std::scoped_lock lock(worker_send_mutex_);
            (void)worker_.SendFrame(worker::WorkerMessageType::RecordSetPaused, &flag, sizeof(flag));
        }
    }

    void StopCapturePipeline(uint32_t finalize_timeout_ms) noexcept {
        stop_requested_.store(true, std::memory_order_release);

        if (worker_.IsLaunched()) {
            {
                std::scoped_lock lock(worker_send_mutex_);
                (void)worker_.SendFrame(worker::WorkerMessageType::RecordStopRequest);
            }
            // Wait for graceful MP4 Finalize + worker exit (or kill Job Object on timeout)
            // BEFORE closing host_read_pipe_ so event_reader_thread_ observes EOF cleanly.
            (void)worker_.WaitForExitOrKill(finalize_timeout_ms);
        }

        if (event_reader_thread_.joinable()) {
            event_reader_thread_.join();
        }

        worker_.Terminate();
        recording_active_ = false;
    }

    void StopAndFinishSession() noexcept {
        async_guard_->alive.store(false, std::memory_order_release);
        theme_sub_.Reset();

        // Dismiss overlay/control UI immediately for snappy feedback while the worker
        // finishes flushing the MP4 moov atom right behind it.
        if (indicator_window_ != nullptr) {
            indicator_window_->CloseIndicator();
            indicator_window_.reset();
        }
        if (control_window_ != nullptr) {
            control_window_->CloseControlBar();
            control_window_.reset();
        }
        if (overlay_ != nullptr) {
            overlay_->CloseOverlay();
            overlay_.reset();
        }

        StopCapturePipeline(/*finalize_timeout_ms=*/8000u);

        in_control_or_recording_.store(false, std::memory_order_release);
        NotifyFinishedOnce();
    }

    void NotifyFinishedOnce() noexcept {
        if (finished_notified_) {
            return;
        }
        finished_notified_ = true;
        if (on_finished_) {
            auto cb = std::move(on_finished_);
            cb();
        }
    }

    ShellHostContext ctx_{};
    SessionFinishedCallback on_finished_;
    std::shared_ptr<SessionAsyncGuard> async_guard_;
    std::shared_ptr<CaptureClock> clock_;
    core::EventBus::ScopedSubscription theme_sub_;

    std::atomic<bool> in_control_or_recording_{false};
    std::atomic<bool> stop_requested_{false};
    bool recording_active_{false};
    bool finished_notified_{false};

    SelectionResult selection_{};
    std::unique_ptr<SelectionOverlayWindow> overlay_;
    std::unique_ptr<RecordTargetIndicatorWindow> indicator_window_;
    std::unique_ptr<RecordControlWindow> control_window_;

    std::mutex worker_send_mutex_;
    os::WorkerProcess worker_;
    std::thread event_reader_thread_;
};

} // namespace

std::unique_ptr<IRecordSession> StartRecordSession(
    const ShellHostContext& ctx,
    SessionFinishedCallback on_finished) {
    auto session = std::make_unique<RecordSessionImpl>(ctx, std::move(on_finished));
    if (!session->StartOverlayPhase()) {
        return nullptr;
    }
    return session;
}

} // namespace liteshell::plugins::screen_capture
