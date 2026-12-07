#include "os/pch.h"
#include "plugins/screen_capture/snip/SnipSession.h"

#include "common/I18n.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "os/system/FileSystemUtils.h"
#include "plugins/screen_capture/common/CaptureCommon.h"
#include "plugins/screen_capture/common/SelectionOverlayWindow.h"

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;

void PostSnipOsd(
    EventBus* event_bus,
    events::MiniOsdKind kind,
    std::wstring_view message,
    uint32_t duration_ms) noexcept {
    if (event_bus == nullptr || message.empty()) {
        return;
    }
    try {
        events::ShowMiniOsdEvent osd{};
        osd.kind = kind;
        osd.messageText = std::wstring(message);
        osd.durationMs = duration_ms;
        event_bus->PostToMainThread(std::move(osd));
    } catch (...) {
    }
}

void ClearSnapshotMemory(CpuDesktopSnapshot& snap) noexcept {
    snap.pixels_pbgra.clear();
    snap.pixels_pbgra.shrink_to_fit();
    snap.monitors.clear();
    snap.monitors.shrink_to_fit();
    snap = {};
}

class SnipSessionImpl final : public ISessionBase {
public:
    SnipSessionImpl(const ShellHostContext& ctx, SessionFinishedCallback on_finished)
        : ctx_(ctx), on_finished_(std::move(on_finished)) {}

    ~SnipSessionImpl() override {
        Cancel();
    }

    [[nodiscard]] bool Start(
        std::shared_ptr<CpuDesktopSnapshot> snapshot,
        std::vector<WindowHitInfo> window_list) {
        if (!snapshot || !snapshot->IsValid()) {
            return false;
        }

        snapshot_ = std::move(snapshot);
        overlay_ = std::make_unique<SelectionOverlayWindow>();
        if (!overlay_->Start(
                ctx_,
                OverlayPurpose::Snip,
                snapshot_,
                std::move(window_list),
                [this](SelectionResult result) {
                    OnSelectionCompleted(std::move(result));
                })) {
            Cancel();
            return false;
        }
        return true;
    }

    void Cancel() noexcept override {
        cancelled_ = true;
        on_finished_ = nullptr;
        if (overlay_ != nullptr) {
            overlay_->CloseOverlay();
            overlay_.reset();
        }
        if (snapshot_) {
            ClearSnapshotMemory(*snapshot_);
            snapshot_.reset();
        }
    }

    void OnDeviceLostRecovered() override {
        if (!cancelled_ && overlay_ != nullptr) {
            overlay_->OnDeviceLostRecovered();
        }
    }

private:
    void OnSelectionCompleted(SelectionResult result) {
        if (cancelled_) {
            return;
        }

        if (overlay_ != nullptr) {
            overlay_->CloseOverlay();
            overlay_.reset();
        }

        std::shared_ptr<CpuDesktopSnapshot> held_snapshot = std::move(snapshot_);
        if (!result.accepted) {
            if (held_snapshot) {
                ClearSnapshotMemory(*held_snapshot);
                held_snapshot.reset();
            }
            result.lasso_points_px.clear();
            result.lasso_points_px.shrink_to_fit();
            if (auto done_cb = std::move(on_finished_)) {
                done_cb();
            }
            return;
        }

        if (!held_snapshot || !held_snapshot->IsValid()) {
            if (held_snapshot) {
                ClearSnapshotMemory(*held_snapshot);
                held_snapshot.reset();
            }
            result.lasso_points_px.clear();
            result.lasso_points_px.shrink_to_fit();
            PostSnipOsd(
                ctx_.eventBus,
                events::MiniOsdKind::ToastError,
                TrZhEn(L"截图失败", L"Screenshot failed"),
                3000);
            if (auto done_cb = std::move(on_finished_)) {
                done_cb();
            }
            return;
        }

        CpuDesktopSnapshot raw_snapshot = std::move(*held_snapshot);
        held_snapshot.reset();

        const bool is_opaque = (result.shape != SelectionShape::FreeformLasso);
        CpuDesktopSnapshot cropped;
        if (result.shape == SelectionShape::FreeformLasso) {
            cropped = CropFreeformFromSnapshot(
                ctx_.renderEngine,
                raw_snapshot,
                result.lasso_points_px);
            ClearSnapshotMemory(raw_snapshot);
        } else {
            cropped = CropOrTakeRectangleFromSnapshot(std::move(raw_snapshot), result.rect_px);
        }

        result.lasso_points_px.clear();
        result.lasso_points_px.shrink_to_fit();

        bool dispatched_save_task = false;
        if (cropped.IsValid()) {
            ComPtr<IWICImagingFactory> fallback_wic;
            IWICImagingFactory* wic_factory =
                (ctx_.renderEngine != nullptr) ? ctx_.renderEngine->GetWicFactoryBase() : nullptr;
            if (wic_factory == nullptr) {
                if (auto wic_res = core::RenderEngine::CreateWorkerWicFactory()) {
                    fallback_wic = std::move(wic_res.Value());
                    wic_factory = fallback_wic.Get();
                }
            }

            const uint32_t img_width = cropped.width;
            const uint32_t img_height = cropped.height;
            std::vector<uint8_t> png_bytes;
            const bool encoded =
                (wic_factory != nullptr) &&
                EncodeSnapshotToPngBytes(wic_factory, cropped, png_bytes, is_opaque) &&
                !png_bytes.empty();

            // Release uncompressed pixel buffer immediately after single WIC PNG encode.
            ClearSnapshotMemory(cropped);

            if (encoded) {
                png_bytes.shrink_to_fit();
                const bool copied_to_clipboard = WritePngAndDelayedDibToClipboard(
                    png_bytes,
                    img_width,
                    img_height);

                bool snip_auto_save = true;
                std::wstring snip_save_dir;
                if (ctx_.configCenter != nullptr) {
                    const auto sc_cfg = ctx_.configCenter->GetConfig().screen_capture_plugin;
                    snip_auto_save = sc_cfg.snip_auto_save;
                    snip_save_dir = sc_cfg.snip_save_dir;
                }

                EventBus* event_bus = ctx_.eventBus;
                if (!snip_auto_save) {
                    png_bytes.clear();
                    png_bytes.shrink_to_fit();
                    dispatched_save_task = true;
                    if (copied_to_clipboard) {
                        PostSnipOsd(
                            event_bus,
                            events::MiniOsdKind::ToastSuccess,
                            TrZhEn(L"截图已复制到剪贴板", L"Screenshot copied to clipboard"),
                            2000);
                    } else {
                        PostSnipOsd(
                            event_bus,
                            events::MiniOsdKind::ToastError,
                            TrZhEn(L"截图失败", L"Screenshot failed"),
                            3000);
                    }
                } else {
                    auto save_png_task =
                        [bytes = std::move(png_bytes),
                         copied_to_clipboard,
                         custom_dir = std::move(snip_save_dir),
                         event_bus]() mutable {
                            bool saved_to_file = false;
                            const std::filesystem::path save_dir = ResolveScreenshotsSaveDir(custom_dir);
                            if (!save_dir.empty() && !bytes.empty()) {
                                const std::filesystem::path out_path = BuildUniqueTimestampedFilePath(
                                    save_dir,
                                    TrZhEn(L"屏幕截图", L"Screenshot"),
                                    L".png");
                                saved_to_file = os::FileSystemUtils::WriteFileAtomic(
                                    out_path,
                                    bytes.data(),
                                    bytes.size());
                            }
                            bytes.clear();
                            bytes.shrink_to_fit();

                            if (copied_to_clipboard && saved_to_file) {
                                PostSnipOsd(
                                    event_bus,
                                    events::MiniOsdKind::ToastSuccess,
                                    TrZhEn(L"截图已复制并保存", L"Screenshot copied and saved"),
                                    2000);
                            } else if (copied_to_clipboard) {
                                PostSnipOsd(
                                    event_bus,
                                    events::MiniOsdKind::ToastWarning,
                                    TrZhEn(L"截图已复制，但保存文件失败", L"Screenshot copied, but failed to save"),
                                    3000);
                            } else if (saved_to_file) {
                                PostSnipOsd(
                                    event_bus,
                                    events::MiniOsdKind::ToastWarning,
                                    TrZhEn(L"截图已保存，但复制到剪贴板失败", L"Screenshot saved, but failed to copy"),
                                    3000);
                            } else {
                                PostSnipOsd(
                                    event_bus,
                                    events::MiniOsdKind::ToastError,
                                    TrZhEn(L"截图失败", L"Screenshot failed"),
                                    3000);
                            }
                        };

                    dispatched_save_task = true;
                    if (ctx_.threadPool != nullptr && ctx_.threadPool->IsRunning()) {
                        ctx_.threadPool->SubmitMta(std::move(save_png_task));
                    } else {
                        save_png_task();
                    }
                }
            }
        }

        if (!dispatched_save_task) {
            PostSnipOsd(
                ctx_.eventBus,
                events::MiniOsdKind::ToastError,
                TrZhEn(L"截图失败", L"Screenshot failed"),
                3000);
        }

        if (auto done_cb = std::move(on_finished_)) {
            done_cb();
        }
    }

    ShellHostContext ctx_{};
    SessionFinishedCallback on_finished_;
    std::shared_ptr<CpuDesktopSnapshot> snapshot_;
    std::unique_ptr<SelectionOverlayWindow> overlay_;
    bool cancelled_{false};
};

} // namespace

std::unique_ptr<ISessionBase> StartSnipSession(
    const ShellHostContext& ctx,
    SessionFinishedCallback on_finished) {
    if (ctx.renderEngine == nullptr || ctx.brushFontCache == nullptr) {
        return nullptr;
    }

    std::vector<WindowHitInfo> window_list = EnumerateVisibleWindowsSnapshot();
    auto snapshot = std::make_shared<CpuDesktopSnapshot>(
        CaptureVirtualDesktopSnapshot(ctx.renderEngine));
    if (!snapshot || !snapshot->IsValid()) {
        PostSnipOsd(
            ctx.eventBus,
            events::MiniOsdKind::ToastError,
            TrZhEn(L"截图失败", L"Screenshot failed"),
            3000);
        return nullptr;
    }

    auto session = std::make_unique<SnipSessionImpl>(ctx, std::move(on_finished));
    if (!session->Start(std::move(snapshot), std::move(window_list))) {
        PostSnipOsd(
            ctx.eventBus,
            events::MiniOsdKind::ToastError,
            TrZhEn(L"截图失败", L"Screenshot failed"),
            3000);
        return nullptr;
    }
    return session;
}

} // namespace liteshell::plugins::screen_capture
