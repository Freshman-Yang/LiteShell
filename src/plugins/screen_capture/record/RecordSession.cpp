#include "os/pch.h"
#include "plugins/screen_capture/record/RecordSession.h"

#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "plugins/screen_capture/common/CaptureCommon.h"
#include "plugins/screen_capture/common/SelectionOverlayWindow.h"
#include "plugins/screen_capture/record/MediaOutputMuxer.h"
#include "plugins/screen_capture/record/RecordControlWindow.h"
#include "plugins/screen_capture/record/RecordTargetIndicatorWindow.h"
#include "plugins/screen_capture/record/WasapiAudioCapturer.h"
#include "plugins/screen_capture/record/WgcVideoCapturer.h"

namespace liteshell::plugins::screen_capture {

namespace {

struct SessionAsyncGuard {
    std::atomic<bool> alive{true};
};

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
            [this](const events::ThemeAndMaterialChangedEvent&) {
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

        StopCapturePipeline();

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
            if (recording_active_ && audio_capturer_ != nullptr) {
                audio_capturer_->UpdateConfig(audio_cfg);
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

        const bool is_sw_encoder = (sc_cfg.record_encoder_mode == "software");
        const uint32_t effective_record_fps = is_sw_encoder
            ? ((sc_cfg.record_fps <= 45u) ? 30u : 60u)
            : ((sc_cfg.record_fps <= 45u) ? 30u : ((sc_cfg.record_fps <= 90u) ? 60u : 120u));

        // 1. Prepare WGC video capturer (if video mode) to resolve exact even-aligned dimensions
        if (!is_audio_only) {
            video_capturer_ = std::make_unique<WgcVideoCapturer>();
            VideoCaptureConfig vcfg{};
            vcfg.shape = selection_.shape;
            vcfg.target_window = selection_.target_window;
            vcfg.target_monitor = selection_.target_monitor;
            vcfg.selection_rect_px = selection_.rect_px;
            vcfg.target_fps = effective_record_fps;

            if (!video_capturer_->Prepare(vcfg)) {
                video_capturer_.reset();
                return false;
            }
        }

        // 2. Always prepare WASAPI dynamic audio capturer (even if all sources start muted in video mode)
        //    so sources can be unmuted/switched/added mid-recording without interrupting the timeline.
        audio_capturer_ = std::make_unique<WasapiAudioCapturer>();
        if (!audio_capturer_->Prepare(initial_audio_cfg)) {
            audio_capturer_.reset();
            if (video_capturer_ != nullptr) {
                video_capturer_->Stop();
                video_capturer_.reset();
            }
            return false;
        }
        if (is_audio_only && audio_capturer_->GetActiveClientCount() == 0) {
            audio_capturer_->Stop();
            audio_capturer_.reset();
            return false;
        }

        // 3. Initialize output MP4/WAV muxer inside its dedicated timestamped folder
        muxer_ = std::make_unique<MediaOutputMuxer>();
        MediaMuxerConfig mux_cfg{};
        mux_cfg.is_audio_only = is_audio_only;
        mux_cfg.video_width = is_audio_only ? 0u : video_capturer_->GetOutputWidth();
        mux_cfg.video_height = is_audio_only ? 0u : video_capturer_->GetOutputHeight();
        mux_cfg.video_fps = effective_record_fps;
        mux_cfg.video_quality = sc_cfg.record_quality;
        mux_cfg.encoder_mode = sc_cfg.record_encoder_mode;
        mux_cfg.video_codec = sc_cfg.record_codec;
        mux_cfg.preferred_gpu_id = sc_cfg.record_gpu_id;
        mux_cfg.custom_save_dir = sc_cfg.record_save_dir;
        mux_cfg.has_audio = true;
        mux_cfg.d3d_device = is_audio_only ? nullptr : video_capturer_->GetD3DDevice();

        if (!muxer_->Initialize(mux_cfg)) {
            StopCapturePipeline();
            return false;
        }

        // 4. Lock t = 00:00 on shared QPC clock and start audio + video producers simultaneously
        clock_->Start();
        MediaOutputMuxer* raw_muxer = muxer_.get();

        if (audio_capturer_ != nullptr) {
            if (!audio_capturer_->Start(
                    clock_,
                    [raw_muxer](
                        std::span<const float> mixed_stereo,
                        std::span<const UnmixedAudioTrackView> unmixed_tracks,
                        int64_t timestamp_hns,
                        int64_t duration_hns) {
                        (void)raw_muxer->WriteAudioChunk(
                            mixed_stereo, unmixed_tracks, timestamp_hns, duration_hns);
                    })) {
                StopCapturePipeline();
                return false;
            }
        }

        if (video_capturer_ != nullptr) {
            auto guard = async_guard_;
            core::EventBus* bus = ctx_.eventBus;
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
            if (!video_capturer_->Start(
                    clock_,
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
                    [this, guard, bus]() {
                        if (bus != nullptr) {
                            bus->PostCallbackToMainThread([this, guard]() {
                                if (guard->alive.load(std::memory_order_acquire)) {
                                    StopAndFinishSession();
                                }
                            });
                        }
                    },
                    std::move(gpu_cb))) {
                StopCapturePipeline();
                return false;
            }
        }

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

    void SetRecordingPaused(bool paused) noexcept {
        if (!recording_active_ || clock_ == nullptr) {
            return;
        }
        if (paused) {
            clock_->SetPaused(true);
            if (video_capturer_ != nullptr) {
                video_capturer_->SetPaused(true);
            }
            if (audio_capturer_ != nullptr) {
                audio_capturer_->SetPaused(true);
            }
            if (indicator_window_ != nullptr) {
                indicator_window_->SetPhase(IndicatorPhase::Paused);
            }
        } else {
            clock_->SetPaused(false);
            if (audio_capturer_ != nullptr) {
                audio_capturer_->SetPaused(false);
            }
            if (video_capturer_ != nullptr) {
                video_capturer_->SetPaused(false);
            }
            if (indicator_window_ != nullptr) {
                indicator_window_->SetPhase(IndicatorPhase::Recording);
            }
        }
    }

    void StopCapturePipeline() noexcept {
        if (video_capturer_ != nullptr) {
            video_capturer_->Stop();
        }
        if (audio_capturer_ != nullptr) {
            audio_capturer_->Stop();
            audio_capturer_.reset();
        }
        if (muxer_ != nullptr) {
            muxer_->Finalize();
            muxer_.reset();
        }
        if (video_capturer_ != nullptr) {
            video_capturer_->ReleaseDevice();
            video_capturer_.reset();
        }
        recording_active_ = false;
    }

    void StopAndFinishSession() noexcept {
        async_guard_->alive.store(false, std::memory_order_release);
        theme_sub_.Reset();

        StopCapturePipeline();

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
    bool recording_active_{false};
    bool finished_notified_{false};

    SelectionResult selection_{};
    std::unique_ptr<SelectionOverlayWindow> overlay_;
    std::unique_ptr<RecordTargetIndicatorWindow> indicator_window_;
    std::unique_ptr<RecordControlWindow> control_window_;
    std::unique_ptr<WgcVideoCapturer> video_capturer_;
    std::unique_ptr<WasapiAudioCapturer> audio_capturer_;
    std::unique_ptr<MediaOutputMuxer> muxer_;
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
