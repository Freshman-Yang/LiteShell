#include "os/pch.h"
#include "plugins/screen_capture/ScreenCapturePlugin.h"

#include "common/I18n.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "os/system/FileSystemUtils.h"
#include "plugins/screen_capture/common/CaptureCommon.h"
#include "plugins/screen_capture/ocr/TextExtractSession.h"
#include "plugins/screen_capture/record/RecordSession.h"
#include "plugins/screen_capture/snip/SnipSession.h"
#include <winrt/base.h>

namespace liteshell::plugins {

namespace {

class ScreenCapturePluginImpl final : public IPlugin {
public:
    ScreenCapturePluginImpl() = default;
    ~ScreenCapturePluginImpl() override {
        Shutdown();
    }

    [[nodiscard]] std::string_view GetModuleId() const noexcept override {
        return "plugin.screen_capture";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        ctx_ = ctx;
        if (ctx_.eventBus == nullptr || ctx_.renderEngine == nullptr || ctx_.brushFontCache == nullptr) {
            return false;
        }

        shutting_down_ = false;
        idle_trim_state_ = std::make_shared<IdleTrimState>();
        idle_trim_state_->bus = ctx_.eventBus;
        idle_trim_state_->self = this;

        screen_capture::InitializeCaptureClipboardHost();

        capture_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestScreenCaptureEvent>(
            [this](const events::RequestScreenCaptureEvent& ev) {
                OnRequestScreenCapture(ev);
            });

        device_lost_sub_ = ctx_.eventBus->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
            [this](const events::D2DDeviceLostRecoveredEvent&) {
                if (overlay_session_ != nullptr) {
                    overlay_session_->OnDeviceLostRecovered();
                }
                if (record_session_ != nullptr) {
                    record_session_->OnDeviceLostRecovered();
                }
            });

        return true;
    }

    void Start() override {
        // Zero background residency: no HWNDs, swap chains, or services created at startup.
    }

    void OnConfigReloaded(ConfigReloadDomain) override {}

    void TrimResources() override {
        if (overlay_session_ == nullptr && record_session_ == nullptr) {
            screen_capture::TrimTransientCaptureMemory(
                ctx_.renderEngine,
                /*unload_delay_dlls=*/true);
        }
    }

    void Shutdown() noexcept override {
        shutting_down_ = true;
        if (idle_trim_state_ != nullptr) {
            idle_trim_state_->alive.store(false, std::memory_order_release);
            (void)idle_trim_state_->seq.fetch_add(1u, std::memory_order_acq_rel);
        }
        if (idle_trim_timer_ != nullptr) {
            ::SetThreadpoolTimer(idle_trim_timer_, nullptr, 0, 0);
            ::WaitForThreadpoolTimerCallbacks(idle_trim_timer_, TRUE);
            ::CloseThreadpoolTimer(idle_trim_timer_);
            idle_trim_timer_ = nullptr;
        }
        if (idle_trim_state_ != nullptr) {
            idle_trim_state_->self = nullptr;
            idle_trim_state_->bus = nullptr;
            idle_trim_state_.reset();
        }

        capture_sub_.Reset();
        device_lost_sub_.Reset();

        if (overlay_session_ != nullptr) {
            overlay_session_->Cancel();
            overlay_session_.reset();
        }
        if (record_session_ != nullptr) {
            record_session_->Cancel();
            record_session_.reset();
        }
        screen_capture::ShutdownCaptureClipboardHost();
        screen_capture::TrimTransientCaptureMemory(ctx_.renderEngine);
    }

private:
    struct IdleTrimState : std::enable_shared_from_this<IdleTrimState> {
        std::atomic<bool> alive{true};
        std::atomic<uint64_t> seq{0};
        core::EventBus* bus{nullptr};
        ScreenCapturePluginImpl* self{nullptr};
    };

    static void CALLBACK IdleTrimTimerCallback(
        PTP_CALLBACK_INSTANCE /*instance*/,
        PVOID context,
        PTP_TIMER /*timer*/) noexcept {
        auto* raw_state = static_cast<IdleTrimState*>(context);
        if (raw_state == nullptr || !raw_state->alive.load(std::memory_order_acquire)) {
            return;
        }
        try {
            auto guard = raw_state->shared_from_this();
            core::EventBus* bus = guard->bus;
            if (bus == nullptr || !guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            const uint64_t expected_seq = guard->seq.load(std::memory_order_acquire);
            {
                const HRESULT hr_com = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                try {
                    winrt::clear_factory_cache();
                } catch (...) {
                }
                ::CoFreeUnusedLibrariesEx(0, 0);
                ::CoFreeUnusedLibrariesEx(0, 0);
                if (SUCCEEDED(hr_com)) {
                    ::CoUninitialize();
                }
            }
            bus->PostCallbackToMainThread([guard, expected_seq]() noexcept {
                if (!guard->alive.load(std::memory_order_acquire) ||
                    guard->seq.load(std::memory_order_acquire) != expected_seq ||
                    guard->self == nullptr) {
                    return;
                }
                guard->self->OnDelayedIdleTrim(expected_seq);
            });
        } catch (...) {
        }
    }

    void CancelDelayedIdleTrim() noexcept {
        if (idle_trim_state_ != nullptr) {
            (void)idle_trim_state_->seq.fetch_add(1u, std::memory_order_acq_rel);
        }
        if (idle_trim_timer_ != nullptr) {
            ::SetThreadpoolTimer(idle_trim_timer_, nullptr, 0, 0);
        }
    }

    void ScheduleDelayedIdleTrim() noexcept {
        if (shutting_down_ || idle_trim_state_ == nullptr || ctx_.eventBus == nullptr) {
            return;
        }
        if (idle_trim_timer_ == nullptr) {
            idle_trim_timer_ = ::CreateThreadpoolTimer(
                &ScreenCapturePluginImpl::IdleTrimTimerCallback,
                idle_trim_state_.get(),
                nullptr);
            if (idle_trim_timer_ == nullptr) {
                return;
            }
        }

        (void)idle_trim_state_->seq.fetch_add(1u, std::memory_order_acq_rel);

        constexpr LONGLONG kDelayedTrimRelativeHns = -15'000'000LL; // 1500 ms
        ULARGE_INTEGER uli{};
        uli.QuadPart = static_cast<ULONGLONG>(kDelayedTrimRelativeHns);
        FILETIME due_time{};
        due_time.dwLowDateTime = uli.LowPart;
        due_time.dwHighDateTime = uli.HighPart;
        ::SetThreadpoolTimer(idle_trim_timer_, &due_time, 0, 50);
    }

    void OnDelayedIdleTrim(uint64_t expected_seq) noexcept {
        if (shutting_down_ ||
            idle_trim_state_ == nullptr ||
            idle_trim_state_->seq.load(std::memory_order_acquire) != expected_seq) {
            return;
        }
        if (overlay_session_ == nullptr && record_session_ == nullptr) {
            screen_capture::TrimTransientCaptureMemory(
                ctx_.renderEngine,
                /*unload_delay_dlls=*/true);
        }
    }

    void OnRequestScreenCapture(const events::RequestScreenCaptureEvent& ev) {
        if (shutting_down_ || ctx_.eventBus == nullptr) {
            return;
        }

        CancelDelayedIdleTrim();

        if (ev.kind == events::ScreenCaptureKind::FullScreenSave) {
            auto snap = screen_capture::CaptureVirtualDesktopSnapshot(ctx_.renderEngine);
            if (!snap.IsValid()) {
                events::ShowMiniOsdEvent osd{};
                osd.kind = events::MiniOsdKind::ToastError;
                osd.messageText = std::wstring(TrZhEn(L"截图失败", L"Screenshot failed"));
                osd.durationMs = 2500;
                ctx_.eventBus->Publish(osd);
                TrimIfIdle();
                return;
            }
            const uint32_t img_w = static_cast<uint32_t>(snap.width);
            const uint32_t img_h = static_cast<uint32_t>(snap.height);
            std::vector<uint8_t> png_bytes;
            IWICImagingFactory* wic_factory =
                (ctx_.renderEngine != nullptr) ? ctx_.renderEngine->GetWicFactory() : nullptr;
            const bool encoded =
                (wic_factory != nullptr) &&
                screen_capture::EncodeSnapshotToPngBytes(wic_factory, snap, png_bytes, /*is_opaque=*/true) &&
                !png_bytes.empty();
            snap.pixels_pbgra.clear();
            snap.pixels_pbgra.shrink_to_fit();

            if (!encoded) {
                events::ShowMiniOsdEvent osd{};
                osd.kind = events::MiniOsdKind::ToastError;
                osd.messageText = std::wstring(TrZhEn(L"截图失败", L"Screenshot failed"));
                osd.durationMs = 2500;
                ctx_.eventBus->Publish(osd);
                TrimIfIdle();
                return;
            }

            png_bytes.shrink_to_fit();
            const bool copied = screen_capture::WritePngAndDelayedDibToClipboard(
                png_bytes, img_w, img_h);

            std::wstring custom_dir;
            if (ctx_.configCenter != nullptr) {
                custom_dir = ctx_.configCenter->GetConfig().screen_capture_plugin.snip_save_dir;
            }
            core::EventBus* event_bus = ctx_.eventBus;
            auto save_task = [bytes = std::move(png_bytes),
                              custom_dir = std::move(custom_dir),
                              copied,
                              event_bus]() mutable {
                bool saved = false;
                const std::filesystem::path save_dir =
                    screen_capture::ResolveScreenshotsSaveDir(custom_dir, true);
                if (!save_dir.empty() && !bytes.empty()) {
                    const std::filesystem::path out_path =
                        screen_capture::BuildUniqueTimestampedFilePath(
                            save_dir,
                            TrZhEn(L"屏幕截图", L"Screenshot"),
                            L".png");
                    saved = os::FileSystemUtils::WriteFileAtomic(
                        out_path, bytes.data(), bytes.size());
                }
                bytes.clear();
                bytes.shrink_to_fit();
                if (event_bus != nullptr) {
                    events::ShowMiniOsdEvent osd{};
                    if (saved && copied) {
                        osd.kind = events::MiniOsdKind::ToastSuccess;
                        osd.messageText = std::wstring(
                            TrZhEn(L"全屏截图已复制并保存", L"Fullscreen screenshot copied & saved"));
                        osd.durationMs = 2000;
                    } else if (saved) {
                        osd.kind = events::MiniOsdKind::ToastSuccess;
                        osd.messageText = std::wstring(
                            TrZhEn(L"全屏截图已保存", L"Fullscreen screenshot saved"));
                        osd.durationMs = 2000;
                    } else if (copied) {
                        osd.kind = events::MiniOsdKind::ToastWarning;
                        osd.messageText = std::wstring(
                            TrZhEn(L"全屏截图已复制，但保存失败", L"Screenshot copied, save failed"));
                        osd.durationMs = 2500;
                    } else {
                        osd.kind = events::MiniOsdKind::ToastError;
                        osd.messageText = std::wstring(TrZhEn(L"截图失败", L"Screenshot failed"));
                        osd.durationMs = 2500;
                    }
                    event_bus->PostToMainThread(std::move(osd));
                }
            };
            if (ctx_.threadPool != nullptr) {
                ctx_.threadPool->SubmitMta(std::move(save_task));
            } else {
                save_task();
            }
            TrimIfIdle();
            return;
        }

        if (ev.kind == events::ScreenCaptureKind::Record) {
            if (record_session_ != nullptr) {
                if (record_session_->IsInControlOrRecordingPhase()) {
                    record_session_->FocusControlBar();
                    return;
                }
                record_session_->Cancel();
                record_session_.reset();
            }
            if (overlay_session_ != nullptr) {
                overlay_session_->Cancel();
                overlay_session_.reset();
            }

            const uint64_t token = ++next_record_token_;
            record_session_ = screen_capture::StartRecordSession(ctx_, [this, token]() {
                if (shutting_down_ || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, token]() {
                    if (!shutting_down_ && token == next_record_token_ && record_session_ != nullptr) {
                        record_session_->Cancel();
                        record_session_.reset();
                        TrimIfIdle();
                    }
                });
            });
            if (record_session_ == nullptr) {
                TrimIfIdle();
            }
            return;
        }

        // Snip or TextExtract
        if (overlay_session_ != nullptr) {
            overlay_session_->Cancel();
            overlay_session_.reset();
        }
        if (record_session_ != nullptr && !record_session_->IsInControlOrRecordingPhase()) {
            record_session_->Cancel();
            record_session_.reset();
        }

        const uint64_t token = ++next_overlay_token_;
        auto on_done = [this, token]() {
            if (shutting_down_ || ctx_.eventBus == nullptr) {
                return;
            }
            ctx_.eventBus->PostCallbackToMainThread([this, token]() {
                if (!shutting_down_ && token == next_overlay_token_ && overlay_session_ != nullptr) {
                    overlay_session_->Cancel();
                    overlay_session_.reset();
                    TrimIfIdle();
                }
            });
        };

        if (ev.kind == events::ScreenCaptureKind::Snip) {
            overlay_session_ = screen_capture::StartSnipSession(ctx_, std::move(on_done));
        } else {
            overlay_session_ = screen_capture::StartTextExtractSession(ctx_, std::move(on_done));
        }
        if (overlay_session_ == nullptr) {
            TrimIfIdle();
        }
    }

    void TrimIfIdle() noexcept {
        if (overlay_session_ == nullptr && record_session_ == nullptr) {
            screen_capture::TrimTransientCaptureMemory(ctx_.renderEngine);
            ScheduleDelayedIdleTrim();
        }
    }

    ShellHostContext ctx_{};
    bool shutting_down_{false};
    std::shared_ptr<IdleTrimState> idle_trim_state_;
    PTP_TIMER idle_trim_timer_{nullptr};
    core::EventBus::ScopedSubscription capture_sub_;
    core::EventBus::ScopedSubscription device_lost_sub_;

    uint64_t next_overlay_token_{0};
    uint64_t next_record_token_{0};
    std::unique_ptr<screen_capture::ISessionBase> overlay_session_;
    std::unique_ptr<screen_capture::IRecordSession> record_session_;
};

} // namespace

std::unique_ptr<IPlugin> CreateScreenCapturePlugin() {
    return std::make_unique<ScreenCapturePluginImpl>();
}

} // namespace liteshell::plugins
