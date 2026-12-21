#include "os/pch.h"
#include "AudioOutputSubView.h"
#include "QuickSettingsStyle.h"
#include "ui/LayoutEngine.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules {

// ============================================================================
// Scrollable & Clipped Inner Viewport Hosting Device Rows & App Mixer Sliders
// ============================================================================

class AudioOutputSubView::ContentViewport final : public Widget {
public:
    explicit ContentViewport(AudioOutputSubView* owner) : owner_(owner) {
        SetClipToBounds(true);
    }

    CursorType GetCursorAt(PointF local_pos_dip) const noexcept override {
        if (owner_ != nullptr) {
            if (owner_->GetMaxScrollY() > 0.5f &&
                owner_->GetScrollbarTrackRectLocal().Contains(local_pos_dip)) {
                return CursorType::Arrow;
            }
            if (owner_->HitTestViewport(local_pos_dip).has_value()) {
                return CursorType::Hand;
            }
        }
        return CursorType::Arrow;
    }

    std::wstring GetTooltipTextAt(PointF local_pos_dip) const override {
        if (owner_ != nullptr) {
            if (owner_->GetMaxScrollY() > 0.5f &&
                owner_->GetScrollbarTrackRectLocal().Contains(local_pos_dip)) {
                return {};
            }
            return owner_->GetViewportTooltipAt(local_pos_dip);
        }
        return {};
    }

    void OnPaint(const PaintContext& ctx) override {
        if (owner_ != nullptr) {
            owner_->PaintScrollableContent(ctx);
        }
    }

    void OnPaintOverlay(const PaintContext& ctx) override {
        if (owner_ != nullptr) {
            owner_->PaintScrollOverlay(ctx);
        }
    }

    void OnMouseMove(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        const RectF vp = GetLocalBounds();
        const SectionMetrics m = owner_->ComputeSectionMetrics();
        const float max_scroll = owner_->GetMaxScrollY();
        const RectF track_rc = owner_->GetScrollbarTrackRectLocal();
        if (owner_->scrollbar_.dragging) {
            bool changed = false;
            owner_->scrollbar_.HandleMouseMove(
                track_rc,
                m.total_content_h,
                vp.Height(),
                event.local_pos_dip,
                owner_->scroll_offset_y_,
                &changed);
            if (changed) {
                owner_->smooth_scroll_.Cancel(owner_->GetHost(), owner_->scroll_offset_y_);
                owner_->LayoutSessionSliders();
                Invalidate();
            }
            event.handled = true;
            return;
        }
        const bool sb_hover_changed = owner_->scrollbar_.UpdateHover(
            max_scroll > 0.5f, track_rc, event.local_pos_dip);
        const auto hit = owner_->scrollbar_.hovered
            ? std::nullopt
            : owner_->HitTestViewport(event.local_pos_dip);
        if (hit != owner_->hovered_hit_ || sb_hover_changed) {
            const auto prev_hit = owner_->hovered_hit_;
            owner_->hovered_hit_ = hit;
            if (sb_hover_changed) {
                InvalidateLocalRect(track_rc.Inflate(2.0f, 2.0f));
            }
            if (prev_hit != hit) {
                if (prev_hit.has_value()) {
                    const RectF r = owner_->GetViewportHitRectLocal(*prev_hit);
                    if (!r.IsEmpty()) {
                        InvalidateLocalRect(r.Inflate(2.0f, 2.0f));
                    }
                }
                if (hit.has_value()) {
                    const RectF r = owner_->GetViewportHitRectLocal(*hit);
                    if (!r.IsEmpty()) {
                        InvalidateLocalRect(r.Inflate(2.0f, 2.0f));
                    }
                }
            }
        }
    }

    void OnMouseLeave(MouseEvent& event) override {
        (void)event;
        if (owner_ == nullptr) {
            return;
        }
        if (!owner_->scrollbar_.dragging && owner_->scrollbar_.hovered) {
            owner_->scrollbar_.hovered = false;
            InvalidateLocalRect(owner_->GetScrollbarTrackRectLocal().Inflate(2.0f, 2.0f));
        }
        if (owner_->hovered_hit_.has_value()) {
            const RectF r = owner_->GetViewportHitRectLocal(*owner_->hovered_hit_);
            owner_->hovered_hit_.reset();
            if (!r.IsEmpty()) {
                InvalidateLocalRect(r.Inflate(2.0f, 2.0f));
            }
        }
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }
        const RectF vp = GetLocalBounds();
        const SectionMetrics m = owner_->ComputeSectionMetrics();
        const RectF track_rc = owner_->GetScrollbarTrackRectLocal();
        if (owner_->scrollbar_.HandleMouseDown(
                track_rc,
                m.total_content_h,
                vp.Height(),
                event.local_pos_dip,
                owner_->scroll_offset_y_)) {
            owner_->smooth_scroll_.Cancel(owner_->GetHost(), owner_->scroll_offset_y_);
            owner_->pressed_hit_.reset();
            owner_->hovered_hit_.reset();
            CaptureMouse();
            owner_->LayoutSessionSliders();
            Invalidate();
            event.handled = true;
            return;
        }
        const auto hit = owner_->HitTestViewport(event.local_pos_dip);
        if (hit.has_value()) {
            owner_->pressed_hit_ = hit;
            CaptureMouse();
            const RectF r = owner_->GetViewportHitRectLocal(*hit);
            if (!r.IsEmpty()) {
                InvalidateLocalRect(r.Inflate(2.0f, 2.0f));
            } else {
                Invalidate();
            }
            event.handled = true;
        }
    }

    void OnMouseUp(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }
        const RectF track_rc = owner_->GetScrollbarTrackRectLocal();
        if (owner_->scrollbar_.HandleMouseUp(
                owner_->GetMaxScrollY() > 0.5f, track_rc, event.local_pos_dip)) {
            ReleaseMouseCapture();
            const auto next_hit = owner_->scrollbar_.hovered
                ? std::nullopt
                : owner_->HitTestViewport(event.local_pos_dip);
            owner_->hovered_hit_ = next_hit;
            InvalidateLocalRect(track_rc.Inflate(2.0f, 2.0f));
            if (next_hit.has_value()) {
                const RectF r = owner_->GetViewportHitRectLocal(*next_hit);
                if (!r.IsEmpty()) {
                    InvalidateLocalRect(r.Inflate(2.0f, 2.0f));
                }
            }
            event.handled = true;
            return;
        }
        if (owner_->pressed_hit_.has_value()) {
            const ViewportHit pressed = *owner_->pressed_hit_;
            owner_->pressed_hit_.reset();
            ReleaseMouseCapture();

            const auto released = owner_->HitTestViewport(event.local_pos_dip);
            if (released.has_value() && *released == pressed) {
                owner_->HandleViewportHitClicked(pressed);
            } else {
                const RectF r = owner_->GetViewportHitRectLocal(pressed);
                if (!r.IsEmpty()) {
                    InvalidateLocalRect(r.Inflate(2.0f, 2.0f));
                } else {
                    Invalidate();
                }
            }
            event.handled = true;
        }
    }

    void OnMouseCaptureLost() override {
        if (owner_ == nullptr) {
            return;
        }
        if (owner_->scrollbar_.dragging) {
            owner_->scrollbar_.dragging = false;
            owner_->scrollbar_.hovered = false;
            InvalidateLocalRect(owner_->GetScrollbarTrackRectLocal().Inflate(2.0f, 2.0f));
        }
        if (owner_->pressed_hit_.has_value()) {
            const RectF r = owner_->GetViewportHitRectLocal(*owner_->pressed_hit_);
            owner_->pressed_hit_.reset();
            if (!r.IsEmpty()) {
                InvalidateLocalRect(r.Inflate(2.0f, 2.0f));
            } else {
                Invalidate();
            }
        }
    }

    void OnMouseWheel(MouseEvent& event) override {
        if (owner_ != nullptr && std::abs(event.wheel_delta) > 0.01f) {
            owner_->ScrollByWheelDelta(event.wheel_delta, event.raw_wheel_delta, event.local_pos_dip);
            event.handled = true;
        }
    }

private:
    AudioOutputSubView* owner_ = nullptr;
};

// ============================================================================
// AudioOutputSubView Implementation
// ============================================================================

AudioOutputSubView::AudioOutputSubView() {
    SetFocusable(true);

    back_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    back_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    back_btn_->SetIconGlyph(FluentIconGlyph::ArrowLeft, 15.0f);
    back_btn_->SetCornerRadius(qs_style::kButtonRadiusDip);
    back_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (on_back_requested_) {
            on_back_requested_();
        }
    });

    refresh_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    refresh_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    refresh_btn_->SetIconGlyph(FluentIconGlyph::Refresh, 14.0f);
    refresh_btn_->SetCornerRadius(qs_style::kButtonRadiusDip);
    refresh_btn_->SetTooltipText(TrZhEnC(L"刷新", L"Refresh"));
    refresh_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        RefreshAllFromService();
    });

    scroll_viewport_ = std::make_shared<ContentViewport>(this);

    output_volume_slider_ = std::make_shared<SliderControl>(0.0f, 100.0f, 100.0f);
    ApplyStyleToSlider(output_volume_slider_.get());
    output_volume_slider_->SetRange(0.0f, 100.0f);
    output_volume_slider_->SetWheelStep(5.0f);
    output_volume_slider_->SetMutedAppearance(false);
    output_volume_slider_->SetLeadingIcon(FluentIconGlyph::Volume3, true);
    output_volume_slider_->SetLeadingIconTooltip(TrZhEnC(L"静音", L"Mute"));
    output_volume_slider_->SetVisible(false);
    output_volume_slider_->SetOnLeadingIconClicked([this](SliderControl*) {
        HandleOutputMuteToggled();
    });
    output_volume_slider_->SetOnValueChanged([this](SliderControl*, float value, bool from_user) {
        if (from_user) {
            HandleOutputVolumeChanged(value);
        }
    });
    scroll_viewport_->AddChild(output_volume_slider_);

    mic_volume_slider_ = std::make_shared<SliderControl>(0.0f, 100.0f, 100.0f);
    ApplyStyleToSlider(mic_volume_slider_.get());
    mic_volume_slider_->SetRange(0.0f, 100.0f);
    mic_volume_slider_->SetWheelStep(5.0f);
    mic_volume_slider_->SetMutedAppearance(false);
    mic_volume_slider_->SetLeadingIcon(FluentIconGlyph::Microphone, true);
    mic_volume_slider_->SetLeadingIconTooltip(TrZhEnC(L"麦克风静音", L"Mute microphone"));
    mic_volume_slider_->SetVisible(false);
    mic_volume_slider_->SetOnLeadingIconClicked([this](SliderControl*) {
        HandleMicMuteToggled();
    });
    mic_volume_slider_->SetOnValueChanged([this](SliderControl*, float value, bool from_user) {
        if (from_user) {
            HandleMicVolumeChanged(value);
        }
    });
    scroll_viewport_->AddChild(mic_volume_slider_);

    reset_apps_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    reset_apps_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    reset_apps_btn_->SetIconGlyph(FluentIconGlyph::Restart, 12.5f);
    reset_apps_btn_->SetCornerRadius(qs_style::kButtonRadiusDip);
    reset_apps_btn_->SetTooltipText(
        TrZhEnC(L"重置应用音量与设备首选项", L"Reset app volumes and device preferences"));
    reset_apps_btn_->SetVisible(false);
    reset_apps_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.audioService != nullptr) {
            ctx_.audioService->ResetAllAppAudioPreferences();
        }
    });
    scroll_viewport_->AddChild(reset_apps_btn_);

    AddChild(back_btn_);
    AddChild(refresh_btn_);
    AddChild(scroll_viewport_);
}

void AudioOutputSubView::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    RefreshDevicesFromService();
}

FluentIconGlyph AudioOutputSubView::SelectOutputVolumeGlyph(
    int32_t volume_percent,
    bool is_muted,
    bool has_endpoint) noexcept {
    if (!has_endpoint || is_muted || volume_percent <= 0) {
        return FluentIconGlyph::VolumeMute;
    }
    if (volume_percent < 33) {
        return FluentIconGlyph::Volume1;
    }
    if (volume_percent < 66) {
        return FluentIconGlyph::Volume2;
    }
    return FluentIconGlyph::Volume3;
}

void AudioOutputSubView::ApplyStyleToSlider(SliderControl* slider) const {
    if (slider == nullptr) {
        return;
    }
    const bool is_standard = (slider_style_ == ui::SliderVisualStyle::Standard);
    slider->SetVisualStyle(slider_style_);
    slider->SetCapsuleSurfaceElevated(false);
    slider->SetShowInlineValueText(!is_standard);
    slider->SetInlineValueOnlyOnInteract(true);
    slider->SetShowValueBubble(is_standard);
}

void AudioOutputSubView::SetSliderStyle(ui::SliderVisualStyle style) {
    slider_style_ = style;
    ApplyStyleToSlider(output_volume_slider_.get());
    ApplyStyleToSlider(mic_volume_slider_.get());
    for (auto& entry : session_sliders_) {
        ApplyStyleToSlider(entry.second.get());
    }
    Invalidate();
}

void AudioOutputSubView::SetDevices(const std::vector<AudioDeviceInfo>& devices) {
    devices_ = devices;
    if (hovered_hit_.has_value() &&
        hovered_hit_->kind == ViewportHitKind::OutputDeviceRow &&
        hovered_hit_->index >= devices_.size()) {
        hovered_hit_.reset();
    }
    if (pressed_hit_.has_value() &&
        pressed_hit_->kind == ViewportHitKind::OutputDeviceRow &&
        pressed_hit_->index >= devices_.size()) {
        pressed_hit_.reset();
    }
    SyncOutputSliderVisuals();
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    LayoutSessionSliders();
    NotifyContentHeightChangedIfNeeded();
    Invalidate();
}

void AudioOutputSubView::SetOutputState(
    std::vector<os::AudioDeviceInfo> devices,
    bool has_output_endpoint,
    bool is_output_muted,
    int32_t output_volume_percent) {
    devices_ = std::move(devices);
    has_output_endpoint_ = has_output_endpoint;

    if (!output_volume_slider_ || !output_volume_slider_->IsDraggingThumb()) {
        is_output_muted_ = is_output_muted;
        output_volume_percent_ = std::clamp(output_volume_percent, 0, 100);
    }

    if (hovered_hit_.has_value() &&
        hovered_hit_->kind == ViewportHitKind::OutputDeviceRow &&
        hovered_hit_->index >= devices_.size()) {
        hovered_hit_.reset();
    }
    if (pressed_hit_.has_value() &&
        pressed_hit_->kind == ViewportHitKind::OutputDeviceRow &&
        pressed_hit_->index >= devices_.size()) {
        pressed_hit_.reset();
    }

    SyncOutputSliderVisuals();
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    LayoutSessionSliders();
    NotifyContentHeightChangedIfNeeded();
    Invalidate();
}

void AudioOutputSubView::SetCaptureState(
    std::vector<os::AudioDeviceInfo> capture_devices,
    bool has_capture_endpoint,
    bool is_mic_muted,
    int32_t mic_volume_percent) {
    capture_devices_ = std::move(capture_devices);
    has_capture_endpoint_ = has_capture_endpoint;

    if (!mic_volume_slider_ || !mic_volume_slider_->IsDraggingThumb()) {
        is_mic_muted_ = is_mic_muted;
        mic_volume_percent_ = std::clamp(mic_volume_percent, 0, 100);
    }

    if (hovered_hit_.has_value() &&
        hovered_hit_->kind == ViewportHitKind::CaptureDeviceRow &&
        hovered_hit_->index >= capture_devices_.size()) {
        hovered_hit_.reset();
    }
    if (pressed_hit_.has_value() &&
        pressed_hit_->kind == ViewportHitKind::CaptureDeviceRow &&
        pressed_hit_->index >= capture_devices_.size()) {
        pressed_hit_.reset();
    }

    SyncMicSliderVisuals();
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    LayoutSessionSliders();
    NotifyContentHeightChangedIfNeeded();
    Invalidate();
}

void AudioOutputSubView::SetAppSessions(const std::vector<AudioAppSessionInfo>& sessions) {
    app_sessions_ = sessions;

    bool expanded_still_exists = false;
    // Preserve active drag state so async refreshes never fight the user's thumb
    for (auto& session : app_sessions_) {
        if (!expanded_session_key_.empty() &&
            !session.is_system_sounds &&
            session.session_id == expanded_session_key_) {
            expanded_still_exists = true;
        }
        auto it = session_sliders_.find(session.session_id);
        if (it != session_sliders_.end() && it->second && it->second->IsDraggingThumb()) {
            session.volume_percent = std::clamp(
                static_cast<int32_t>(std::lround(it->second->GetValue())), 0, 100);
            if (session.volume_percent > 0) {
                session.is_muted = false;
            }
        }
    }

    if (!expanded_still_exists) {
        expanded_session_key_.clear();
    }

    auto is_app_hit = [](ViewportHitKind k) noexcept {
        return k == ViewportHitKind::AppExpandToggle ||
               k == ViewportHitKind::AppOutputDevicePill ||
               k == ViewportHitKind::AppInputDevicePill;
    };
    if (hovered_hit_.has_value() &&
        is_app_hit(hovered_hit_->kind) &&
        hovered_hit_->index >= app_sessions_.size()) {
        hovered_hit_.reset();
    }
    if (pressed_hit_.has_value() &&
        is_app_hit(pressed_hit_->kind) &&
        pressed_hit_->index >= app_sessions_.size()) {
        pressed_hit_.reset();
    }

    SyncSessionSliders();
    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    LayoutSessionSliders();
    NotifyContentHeightChangedIfNeeded();
    Invalidate();
}

void AudioOutputSubView::UpdatePeakMeters(const os::AudioPeakMeterSnapshot& peaks) {
    auto smooth_peak = [](float raw, float prev) noexcept -> float {
        const float clamped = std::isfinite(raw) ? std::clamp(raw, 0.0f, 1.0f) : 0.0f;
        float smoothed = (clamped >= prev) ? clamped : (prev * 0.78f);
        if (smoothed < 0.005f) {
            smoothed = 0.0f;
        }
        return smoothed;
    };

    smoothed_output_peak_ = smooth_peak(peaks.output_peak, smoothed_output_peak_);
    if (output_volume_slider_) {
        output_volume_slider_->SetPeakMeterLevel(smoothed_output_peak_);
    }

    smoothed_capture_peak_ = smooth_peak(peaks.capture_peak, smoothed_capture_peak_);
    if (mic_volume_slider_) {
        mic_volume_slider_->SetPeakMeterLevel(smoothed_capture_peak_);
    }

    for (auto it = smoothed_session_peaks_.begin(); it != smoothed_session_peaks_.end();) {
        if (session_sliders_.find(it->first) == session_sliders_.end()) {
            it = smoothed_session_peaks_.erase(it);
        } else {
            ++it;
        }
    }

    for (auto& [sid, slider] : session_sliders_) {
        if (!slider) {
            continue;
        }
        float raw = 0.0f;
        if (auto pit = peaks.session_peaks.find(sid); pit != peaks.session_peaks.end()) {
            raw = pit->second;
        }
        float& prev = smoothed_session_peaks_[sid];
        prev = smooth_peak(raw, prev);
        slider->SetPeakMeterLevel(prev);
    }
}

void AudioOutputSubView::RefreshDevicesFromService() {
    if (ctx_.audioService != nullptr) {
        const AudioEndpointSnapshot snap = ctx_.audioService->GetSnapshot();
        SetOutputState(
            snap.has_available_endpoint ? snap.output_devices : std::vector<AudioDeviceInfo>{},
            snap.has_available_endpoint,
            snap.is_muted,
            snap.volume_percent);
        SetCaptureState(
            snap.input_devices,
            snap.has_capture_endpoint,
            snap.is_mic_muted,
            snap.mic_volume_percent);
    }
}

void AudioOutputSubView::RefreshAllFromService() {
    if (ctx_.audioService == nullptr) {
        return;
    }
    const AudioEndpointSnapshot snap = ctx_.audioService->GetSnapshot();
    SetOutputState(
        snap.has_available_endpoint ? snap.output_devices : std::vector<AudioDeviceInfo>{},
        snap.has_available_endpoint,
        snap.is_muted,
        snap.volume_percent);
    SetCaptureState(
        snap.input_devices,
        snap.has_capture_endpoint,
        snap.is_mic_muted,
        snap.mic_volume_percent);
    SetAppSessions(ctx_.audioService->EnumerateAppSessions());
    ctx_.audioService->RefreshAppSessionsAsync();
}

void AudioOutputSubView::OnSubViewShown() {
    scroll_offset_y_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    hovered_hit_.reset();
    pressed_hit_.reset();
    scrollbar_.Reset();
    expanded_session_key_.clear();
    if (refresh_btn_) {
        refresh_btn_->SetTooltipText(TrZhEnC(L"刷新", L"Refresh"));
    }
    if (reset_apps_btn_) {
        reset_apps_btn_->SetTooltipText(
            TrZhEnC(L"重置应用音量与设备首选项", L"Reset app volumes and device preferences"));
    }
    suppress_height_change_notify_ = true;
    RefreshAllFromService();
    suppress_height_change_notify_ = false;
    last_reported_desired_height_dip_ = GetDesiredHeightDip();
}

void AudioOutputSubView::OnSubViewHidden() {
    smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    scrollbar_.Reset();
    smoothed_output_peak_ = 0.0f;
    smoothed_capture_peak_ = 0.0f;
    smoothed_session_peaks_.clear();
    if (output_volume_slider_) {
        output_volume_slider_->SetPeakMeterLevel(0.0f);
    }
    if (mic_volume_slider_) {
        mic_volume_slider_->SetPeakMeterLevel(0.0f);
    }
    for (auto& entry : session_sliders_) {
        if (entry.second) {
            entry.second->SetPeakMeterLevel(0.0f);
        }
    }
    hovered_hit_.reset();
    pressed_hit_.reset();
    if (WidgetHost* host = GetHost(); host != nullptr && host->GetHwnd() != nullptr) {
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(host->GetHwnd());
    }
}

AudioOutputSubView::SectionMetrics AudioOutputSubView::ComputeSectionMetrics() const noexcept {
    SectionMetrics m{};
    float y = kContentTopPaddingDip;

    // Section 1: Output device + master output volume slider
    m.devices_caption_y = y;
    y += kSectionCaptionHeightDip + kSectionCaptionGapDip;

    m.devices_list_y = y;
    if (devices_.empty()) {
        m.devices_list_h = kRowHeightDip;
    } else {
        const size_t n = devices_.size();
        m.devices_list_h = static_cast<float>(n) * kRowHeightDip +
                           static_cast<float>(n - 1) * kRowGapDip;
    }
    y += m.devices_list_h;

    if (ShouldShowOutputSlider()) {
        m.show_output_slider = true;
        y += kRowGapDip + 2.0f;
        m.output_slider_row_y = y;
        m.output_slider_row_h = kAppSliderHeightDip;
        y += m.output_slider_row_h;
    }
    y += kSectionGapDip;

    // Section 2: Input device (Microphone)
    if (ShouldShowCaptureSection()) {
        m.show_capture_section = true;
        m.capture_caption_y = y;
        y += kSectionCaptionHeightDip + kSectionCaptionGapDip;

        m.capture_list_y = y;
        if (!capture_devices_.empty()) {
            const size_t n = capture_devices_.size();
            m.capture_list_h = static_cast<float>(n) * kRowHeightDip +
                               static_cast<float>(n - 1) * kRowGapDip;
            y += m.capture_list_h;
        }

        if (has_capture_endpoint_) {
            m.show_mic_slider = true;
            if (!capture_devices_.empty()) {
                y += kRowGapDip + 2.0f;
            }
            m.mic_slider_row_y = y;
            m.mic_slider_row_h = kAppSliderHeightDip;
            y += m.mic_slider_row_h;
        }
        y += kSectionGapDip;
    }

    // Section 3: App volume mixer
    m.apps_caption_y = y;
    y += kSectionCaptionHeightDip + kSectionCaptionGapDip;

    m.apps_list_y = y;
    if (app_sessions_.empty()) {
        m.apps_list_h = kAppCardHeightDip;
    } else {
        float sum = 0.0f;
        for (size_t i = 0; i < app_sessions_.size(); ++i) {
            if (i > 0) {
                sum += kAppCardGapDip;
            }
            sum += GetAppCardHeight(app_sessions_[i]);
        }
        m.apps_list_h = sum;
    }
    y += m.apps_list_h + kContentBottomPaddingDip;

    m.total_content_h = y;
    return m;
}

float AudioOutputSubView::GetViewportHeightDip() const noexcept {
    if (scroll_viewport_) {
        const float h = scroll_viewport_->GetLocalBounds().Height();
        if (h > 1.0f) {
            return h;
        }
    }
    const RectF local = GetLocalBounds();
    return (std::max)(40.0f, local.Height() - kHeaderHeightDip - 9.0f);
}

float AudioOutputSubView::GetDesiredHeightDip() const noexcept {
    const SectionMetrics m = ComputeSectionMetrics();
    return kHeaderHeightDip + 1.0f + m.total_content_h + 8.0f;
}

float AudioOutputSubView::GetMaxScrollY() const noexcept {
    const SectionMetrics m = ComputeSectionMetrics();
    return (std::max)(0.0f, m.total_content_h - GetViewportHeightDip());
}

RectF AudioOutputSubView::GetScrollbarTrackRectLocal() const noexcept {
    if (!scroll_viewport_) {
        return {};
    }
    const RectF vp = scroll_viewport_->GetLocalBounds();
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(vp.right, 4.0f, vp.bottom - 4.0f);
}

void AudioOutputSubView::NotifyContentHeightChangedIfNeeded() {
    const float desired_h = GetDesiredHeightDip();
    if (std::abs(desired_h - last_reported_desired_height_dip_) <= 0.5f) {
        return;
    }
    last_reported_desired_height_dip_ = desired_h;
    if (!suppress_height_change_notify_ && on_content_height_changed_) {
        on_content_height_changed_();
    }
}

RectF AudioOutputSubView::GetAppExpandButtonRect(const RectF& card_rc) const noexcept {
    const float top_line_y = card_rc.top + 3.0f;
    const float btn_sz = 22.0f;
    return RectF::FromXYWH(
        card_rc.right - btn_sz,
        top_line_y + (kAppTopLineHeightDip - btn_sz) * 0.5f,
        btn_sz,
        btn_sz);
}

RectF AudioOutputSubView::GetAppRoutingPillRect(const RectF& card_rc, bool is_output) const noexcept {
    const float panel_top = card_rc.top + kAppCardHeightDip + 10.0f;
    const float row_y = is_output ? panel_top : (panel_top + 28.0f);
    return RectF::FromXYWH(
        card_rc.left,
        row_y,
        card_rc.Width(),
        26.0f);
}

std::optional<AudioOutputSubView::ViewportHit> AudioOutputSubView::HitTestViewport(
    PointF viewport_local_pt) const noexcept {
    if (!scroll_viewport_) {
        return std::nullopt;
    }
    const RectF vp_local = scroll_viewport_->GetLocalBounds();
    const float row_left = kHorizontalPaddingDip;
    const float row_right = (std::max)(row_left + 80.0f, vp_local.Width() - kHorizontalPaddingDip);
    if (viewport_local_pt.x < row_left || viewport_local_pt.x > row_right ||
        viewport_local_pt.y < vp_local.top || viewport_local_pt.y > vp_local.bottom) {
        return std::nullopt;
    }

    const SectionMetrics m = ComputeSectionMetrics();
    const float content_y = viewport_local_pt.y + scroll_offset_y_;
    const float step = kRowHeightDip + kRowGapDip;

    if (!devices_.empty()) {
        const float rel_y = content_y - m.devices_list_y;
        if (rel_y >= 0.0f && rel_y < m.devices_list_h) {
            const size_t idx = static_cast<size_t>(rel_y / step);
            if (idx < devices_.size() && (rel_y - static_cast<float>(idx) * step) <= kRowHeightDip) {
                return ViewportHit{ViewportHitKind::OutputDeviceRow, idx};
            }
            return std::nullopt;
        }
    }

    if (m.show_capture_section && !capture_devices_.empty()) {
        const float rel_y = content_y - m.capture_list_y;
        if (rel_y >= 0.0f && rel_y < m.capture_list_h) {
            const size_t idx = static_cast<size_t>(rel_y / step);
            if (idx < capture_devices_.size() && (rel_y - static_cast<float>(idx) * step) <= kRowHeightDip) {
                return ViewportHit{ViewportHitKind::CaptureDeviceRow, idx};
            }
            return std::nullopt;
        }
    }

    if (!app_sessions_.empty()) {
        const float content_w = row_right - row_left;
        float cursor_y = m.apps_list_y - scroll_offset_y_;
        for (size_t i = 0; i < app_sessions_.size(); ++i) {
            const AudioAppSessionInfo& session = app_sessions_[i];
            const float card_h = GetAppCardHeight(session);
            const RectF card_rc = RectF::FromXYWH(row_left, cursor_y, content_w, card_h);
            cursor_y += card_h + kAppCardGapDip;

            if (card_rc.bottom < vp_local.top || card_rc.top > vp_local.bottom) {
                continue;
            }
            if (!session.is_system_sounds) {
                const RectF header_hit_rc = RectF::FromXYWH(
                    card_rc.left,
                    card_rc.top,
                    card_rc.Width(),
                    kAppTopLineHeightDip + 4.0f);
                if (header_hit_rc.Contains(viewport_local_pt) ||
                    GetAppExpandButtonRect(card_rc).Contains(viewport_local_pt)) {
                    return ViewportHit{ViewportHitKind::AppExpandToggle, i};
                }
                if (IsSessionExpanded(session)) {
                    if (GetAppRoutingPillRect(card_rc, true).Contains(viewport_local_pt)) {
                        return ViewportHit{ViewportHitKind::AppOutputDevicePill, i};
                    }
                    if (GetAppRoutingPillRect(card_rc, false).Contains(viewport_local_pt)) {
                        return ViewportHit{ViewportHitKind::AppInputDevicePill, i};
                    }
                }
            }
        }
    }

    return std::nullopt;
}

RectF AudioOutputSubView::GetViewportHitRectLocal(ViewportHit hit) const noexcept {
    if (!scroll_viewport_) {
        return {};
    }
    const RectF vp_local = scroll_viewport_->GetLocalBounds();
    const float content_x = kHorizontalPaddingDip;
    const float content_w = (std::max)(80.0f, vp_local.Width() - kHorizontalPaddingDip * 2.0f);
    const SectionMetrics m = ComputeSectionMetrics();
    const float step = kRowHeightDip + kRowGapDip;

    if (hit.kind == ViewportHitKind::OutputDeviceRow) {
        if (hit.index < devices_.size()) {
            const float row_y = m.devices_list_y + static_cast<float>(hit.index) * step - scroll_offset_y_;
            return RectF::FromXYWH(content_x, row_y, content_w, kRowHeightDip);
        }
        return {};
    }
    if (hit.kind == ViewportHitKind::CaptureDeviceRow) {
        if (hit.index < capture_devices_.size()) {
            const float row_y = m.capture_list_y + static_cast<float>(hit.index) * step - scroll_offset_y_;
            return RectF::FromXYWH(content_x, row_y, content_w, kRowHeightDip);
        }
        return {};
    }
    if (hit.index < app_sessions_.size()) {
        float cursor_y = m.apps_list_y - scroll_offset_y_;
        for (size_t i = 0; i < hit.index; ++i) {
            cursor_y += GetAppCardHeight(app_sessions_[i]) + kAppCardGapDip;
        }
        const RectF card_rc = RectF::FromXYWH(
            content_x,
            cursor_y,
            content_w,
            GetAppCardHeight(app_sessions_[hit.index]));
        if (hit.kind == ViewportHitKind::AppExpandToggle) {
            return GetAppExpandButtonRect(card_rc);
        }
        if (hit.kind == ViewportHitKind::AppOutputDevicePill) {
            return GetAppRoutingPillRect(card_rc, true);
        }
        if (hit.kind == ViewportHitKind::AppInputDevicePill) {
            return GetAppRoutingPillRect(card_rc, false);
        }
    }
    return {};
}

std::wstring AudioOutputSubView::GetViewportTooltipAt(PointF viewport_local_pt) const {
    const auto hit = HitTestViewport(viewport_local_pt);
    if (!hit.has_value()) {
        return {};
    }
    if (hit->kind == ViewportHitKind::AppExpandToggle) {
        return std::wstring(TrZhEn(L"展开/收起设备绑定", L"Expand/collapse device routing"));
    }
    if (hit->kind == ViewportHitKind::AppOutputDevicePill && hit->index < app_sessions_.size()) {
        return ResolveAssignedDeviceDisplayName(app_sessions_[hit->index].assigned_output_device_id, true);
    }
    if (hit->kind == ViewportHitKind::AppInputDevicePill && hit->index < app_sessions_.size()) {
        return ResolveAssignedDeviceDisplayName(app_sessions_[hit->index].assigned_input_device_id, false);
    }
    return {};
}

std::wstring AudioOutputSubView::ResolveAssignedDeviceDisplayName(
    const std::wstring& mm_device_id,
    bool is_output) const {
    if (mm_device_id.empty()) {
        return std::wstring(TrZhEn(L"默认", L"Default"));
    }
    const auto& list = is_output ? devices_ : capture_devices_;
    for (const auto& dev : list) {
        if (dev.id == mm_device_id && !dev.friendly_name.empty()) {
            return dev.friendly_name;
        }
    }
    return std::wstring(TrZhEn(L"默认", L"Default"));
}

void AudioOutputSubView::SyncOutputSliderVisuals() {
    if (!output_volume_slider_ || output_volume_slider_->IsDraggingThumb()) {
        return;
    }
    output_volume_slider_->SetTrackEnabled(has_output_endpoint_);
    output_volume_slider_->SetValue(
        has_output_endpoint_ ? static_cast<float>(output_volume_percent_) : 0.0f,
        false,
        false);
    output_volume_slider_->SetMutedAppearance(is_output_muted_ || !has_output_endpoint_);
    output_volume_slider_->SetLeadingIcon(
        SelectOutputVolumeGlyph(output_volume_percent_, is_output_muted_, has_output_endpoint_),
        has_output_endpoint_);
    output_volume_slider_->SetLeadingIconTooltip(
        is_output_muted_
            ? TrZhEnC(L"取消静音", L"Unmute")
            : TrZhEnC(L"静音", L"Mute"));
}

void AudioOutputSubView::SyncMicSliderVisuals() {
    if (!mic_volume_slider_ || mic_volume_slider_->IsDraggingThumb()) {
        return;
    }
    mic_volume_slider_->SetValue(static_cast<float>(mic_volume_percent_), false, false);
    mic_volume_slider_->SetMutedAppearance(is_mic_muted_);
    mic_volume_slider_->SetLeadingIcon(
        is_mic_muted_ ? FluentIconGlyph::MicOff : FluentIconGlyph::Microphone,
        true);
    mic_volume_slider_->SetLeadingIconTooltip(
        is_mic_muted_
            ? TrZhEnC(L"取消麦克风静音", L"Unmute microphone")
            : TrZhEnC(L"麦克风静音", L"Mute microphone"));
}

void AudioOutputSubView::SyncSessionSliders() {
    if (!scroll_viewport_) {
        return;
    }

    std::unordered_set<std::wstring> active_ids;
    active_ids.reserve(app_sessions_.size());
    for (const auto& s : app_sessions_) {
        active_ids.insert(s.session_id);
    }

    // Remove sliders for sessions that disappeared, unless the user is currently dragging one
    for (auto it = session_sliders_.begin(); it != session_sliders_.end();) {
        const bool still_present = (active_ids.find(it->first) != active_ids.end());
        if (!still_present && (!it->second || !it->second->IsDraggingThumb())) {
            if (it->second) {
                scroll_viewport_->RemoveChild(it->second);
            }
            it = session_sliders_.erase(it);
        } else {
            ++it;
        }
    }

    // Create or update sliders for current sessions (reusing existing widgets by session_id)
    for (const auto& session : app_sessions_) {
        auto it = session_sliders_.find(session.session_id);
        std::shared_ptr<SliderControl> slider;

        if (it == session_sliders_.end() || !it->second) {
            slider = std::make_shared<SliderControl>(
                0.0f,
                100.0f,
                static_cast<float>(session.volume_percent));
            ApplyStyleToSlider(slider.get());
            slider->SetRange(0.0f, 100.0f);
            slider->SetWheelStep(5.0f);
            slider->SetMutedAppearance(session.is_muted);
            slider->SetLeadingIcon(
                session.is_muted ? FluentIconGlyph::VolumeMute : FluentIconGlyph::Volume2,
                true);

            const std::wstring sid = session.session_id;
            slider->SetOnLeadingIconClicked([this, sid](SliderControl* sender) {
                HandleSessionMuteToggled(sid, sender);
            });
            slider->SetOnValueChanged([this, sid](SliderControl* sender, float value, bool from_user) {
                if (from_user) {
                    HandleSessionVolumeChanged(sid, sender, value);
                }
            });

            scroll_viewport_->AddChild(slider);
            session_sliders_[session.session_id] = slider;
        } else {
            slider = it->second;
            if (!slider->IsDraggingThumb()) {
                slider->SetValue(static_cast<float>(session.volume_percent), false, false);
                slider->SetMutedAppearance(session.is_muted);
                slider->SetLeadingIcon(
                    session.is_muted ? FluentIconGlyph::VolumeMute : FluentIconGlyph::Volume2,
                    true);
            }
        }
    }
}

void AudioOutputSubView::LayoutSessionSliders() {
    if (!scroll_viewport_) {
        return;
    }

    const RectF vp_local = scroll_viewport_->GetLocalBounds();
    const float vp_w = vp_local.Width();
    const float vp_h = vp_local.Height();
    const float card_left = kHorizontalPaddingDip;
    const float card_w = (std::max)(80.0f, vp_w - kHorizontalPaddingDip * 2.0f);
    const float slider_x = card_left + 2.0f;
    const float slider_w = (std::max)(64.0f, card_w - 4.0f);

    const SectionMetrics m = ComputeSectionMetrics();

    if (output_volume_slider_) {
        if (m.show_output_slider) {
            const float out_slider_y = m.output_slider_row_y - scroll_offset_y_;
            const RectF out_rc = RectF::FromXYWH(slider_x, out_slider_y, slider_w, kAppSliderHeightDip);
            const bool in_viewport = (vp_h > 1.0f) &&
                                     (out_rc.bottom >= -4.0f) &&
                                     (out_rc.top <= vp_h + 4.0f);
            if (in_viewport || output_volume_slider_->IsDraggingThumb()) {
                output_volume_slider_->Arrange(out_rc);
                output_volume_slider_->SetVisible(true);
            } else {
                output_volume_slider_->SetVisible(false);
            }
        } else {
            output_volume_slider_->SetVisible(false);
        }
    }

    if (mic_volume_slider_) {
        if (m.show_capture_section && m.show_mic_slider) {
            const float mic_slider_y = m.mic_slider_row_y - scroll_offset_y_;
            const RectF mic_rc = RectF::FromXYWH(slider_x, mic_slider_y, slider_w, kAppSliderHeightDip);
            const bool in_viewport = (vp_h > 1.0f) &&
                                     (mic_rc.bottom >= -4.0f) &&
                                     (mic_rc.top <= vp_h + 4.0f);
            if (in_viewport || mic_volume_slider_->IsDraggingThumb()) {
                mic_volume_slider_->Arrange(mic_rc);
                mic_volume_slider_->SetVisible(true);
            } else {
                mic_volume_slider_->SetVisible(false);
            }
        } else {
            mic_volume_slider_->SetVisible(false);
        }
    }

    if (reset_apps_btn_) {
        const float btn_sz = 24.0f;
        const float cap_y = m.apps_caption_y - scroll_offset_y_;
        const RectF reset_rc = RectF::FromXYWH(
            card_left + card_w - btn_sz,
            cap_y + (kSectionCaptionHeightDip - btn_sz) * 0.5f,
            btn_sz,
            btn_sz);
        const bool in_viewport = (vp_h > 1.0f) &&
                                 (reset_rc.bottom >= -4.0f) &&
                                 (reset_rc.top <= vp_h + 4.0f);
        if (in_viewport) {
            reset_apps_btn_->Arrange(reset_rc);
            reset_apps_btn_->SetVisible(true);
        } else {
            reset_apps_btn_->SetVisible(false);
        }
    }

    std::unordered_set<std::wstring> arranged_ids;
    arranged_ids.reserve(app_sessions_.size());

    float cursor_y = m.apps_list_y - scroll_offset_y_;
    for (size_t i = 0; i < app_sessions_.size(); ++i) {
        const auto& session = app_sessions_[i];
        const float card_h = GetAppCardHeight(session);
        const float card_y = cursor_y;
        cursor_y += card_h + kAppCardGapDip;

        arranged_ids.insert(session.session_id);

        auto it = session_sliders_.find(session.session_id);
        if (it == session_sliders_.end() || !it->second) {
            continue;
        }

        const auto& slider = it->second;
        const float slider_y = card_y + kAppTopLineHeightDip + 4.0f;
        const RectF slider_rc = RectF::FromXYWH(slider_x, slider_y, slider_w, kAppSliderHeightDip);

        const bool in_viewport = (vp_h > 1.0f) &&
                                 (slider_rc.bottom >= -4.0f) &&
                                 (slider_rc.top <= vp_h + 4.0f);
        if (in_viewport || slider->IsDraggingThumb()) {
            slider->Arrange(slider_rc);
            slider->SetVisible(true);
        } else {
            slider->SetVisible(false);
        }
    }

    // Prune or hide any orphaned sliders kept alive during an active drag
    for (auto it = session_sliders_.begin(); it != session_sliders_.end();) {
        if (arranged_ids.find(it->first) == arranged_ids.end()) {
            if (!it->second || !it->second->IsDraggingThumb()) {
                if (it->second) {
                    scroll_viewport_->RemoveChild(it->second);
                }
                it = session_sliders_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

SizeF AudioOutputSubView::Measure(const SizeF& available_size_dip) {
    const float w = (available_size_dip.width > 0.0f && std::isfinite(available_size_dip.width))
        ? available_size_dip.width
        : 360.0f;
    const float h = (available_size_dip.height > 0.0f && std::isfinite(available_size_dip.height))
        ? available_size_dip.height
        : 368.0f;
    desired_size_dip_ = SizeF{w, h};
    return desired_size_dip_;
}

void AudioOutputSubView::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);

    const float width = final_rect_dip.Width();
    const float height = final_rect_dip.Height();

    if (back_btn_) {
        back_btn_->Arrange(RectF::FromXYWH(
            kHorizontalPaddingDip - 4.0f,
            (kHeaderHeightDip - 32.0f) * 0.5f,
            32.0f,
            32.0f));
    }

    if (refresh_btn_) {
        refresh_btn_->Arrange(RectF::FromXYWH(
            (std::max)(kHorizontalPaddingDip + 40.0f, width - kHorizontalPaddingDip - 28.0f),
            (kHeaderHeightDip - 32.0f) * 0.5f,
            32.0f,
            32.0f));
    }

    if (scroll_viewport_) {
        const float vp_top = kHeaderHeightDip + 1.0f;
        const float vp_h = (std::max)(40.0f, height - vp_top - 8.0f);
        scroll_viewport_->Arrange(RectF::FromXYWH(0.0f, vp_top, width, vp_h));
    }

    const float max_scroll = GetMaxScrollY();
    scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
    LayoutSessionSliders();
}

void AudioOutputSubView::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
    if (!ctx.clip_rect_dip.IsEmpty()) {
        const RectF win = GetWindowBounds();
        const RectF local_clip = ctx.clip_rect_dip.Offset(-win.left, -win.top);
        if (local_clip.top > kHeaderHeightDip + 1.5f) {
            return;
        }
    }
    const float op = ctx.accumulated_opacity;

    auto mod_brush = [&](ThemeBrushRole role, float extra_a = 1.0f) -> ID2D1SolidColorBrush* {
        if (op >= 0.999f && extra_a >= 0.999f) {
            return ctx.brushes->GetBrush(role);
        }
        ColorRgba c = ctx.brushes->GetBrushColor(role);
        c.a *= (op * extra_a);
        return ctx.brushes->GetOrCreateSolidBrush(c);
    };

    ID2D1SolidColorBrush* text_primary = mod_brush(ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* divider_brush = mod_brush(ThemeBrushRole::BorderSubtle);

    // Header Title ("音频与音量合成" / "Sound & volume mixer")
    const float title_x = qs_style::kHeaderTitleXDip;
    const float right_reserve = kHorizontalPaddingDip + 34.0f;
    const float title_w = (std::max)(60.0f, local.Width() - title_x - right_reserve);
    if (text_primary != nullptr) {
        if (auto title_layout = ctx.brushes->GetOrCreateTextLayout(
                TrZhEnC(L"音频与音量合成", L"Sound & volume mixer"),
                TextFormatRole::Body,
                title_w,
                kHeaderHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, 0.0f), title_layout.Get(), text_primary);
        }
    }

    // Subtle 1px Header Divider
    if (divider_brush != nullptr) {
        const float y_px = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
        ctx.dc->DrawLine(
            D2D1::Point2F(0.0f, y_px),
            D2D1::Point2F(local.right, y_px),
            divider_brush,
            1.0f);
    }
}

void AudioOutputSubView::PaintScrollableContent(const PaintContext& ctx) {
    if (!ctx.IsValid() || !scroll_viewport_) {
        return;
    }

    const RectF vp = scroll_viewport_->GetLocalBounds();
    float clip_top = -2.0f;
    float clip_bottom = vp.bottom + 2.0f;
    if (!ctx.clip_rect_dip.IsEmpty()) {
        const RectF vp_win = scroll_viewport_->GetWindowBounds();
        const RectF local_clip = ctx.clip_rect_dip.Offset(-vp_win.left, -vp_win.top);
        if (local_clip.bottom < -2.0f || local_clip.top > vp.bottom + 2.0f) {
            return;
        }
        clip_top = (std::max)(clip_top, local_clip.top - 2.0f);
        clip_bottom = (std::min)(clip_bottom, local_clip.bottom + 2.0f);
    }
    const float op = ctx.accumulated_opacity;
    const bool is_dark_theme = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);

    auto mod_brush = [&](ThemeBrushRole role, float extra_a = 1.0f) -> ID2D1SolidColorBrush* {
        if (op >= 0.999f && extra_a >= 0.999f) {
            return ctx.brushes->GetBrush(role);
        }
        ColorRgba c = ctx.brushes->GetBrushColor(role);
        c.a *= (op * extra_a);
        return ctx.brushes->GetOrCreateSolidBrush(c);
    };

    ID2D1SolidColorBrush* text_primary = mod_brush(ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* text_secondary = mod_brush(ThemeBrushRole::TextSecondary);
    ID2D1SolidColorBrush* accent_brush = mod_brush(ThemeBrushRole::AccentTextFill);
    ID2D1SolidColorBrush* success_brush = mod_brush(ThemeBrushRole::Success, 0.95f);

    auto* caption_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        11.5f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    auto* label_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        12.5f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    auto* pill_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        11.5f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_TRAILING,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    auto* empty_fmt = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        12.5f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);

    const float content_x = kHorizontalPaddingDip;
    const float content_w = (std::max)(80.0f, vp.Width() - kHorizontalPaddingDip * 2.0f);
    const SectionMetrics m = ComputeSectionMetrics();

    // ------------------------------------------------------------------------
    // Section 1: 输出设备 (Output device)
    // ------------------------------------------------------------------------
    const float dev_cap_y = m.devices_caption_y - scroll_offset_y_;
    if (text_secondary != nullptr && dev_cap_y + kSectionCaptionHeightDip >= clip_top && dev_cap_y <= clip_bottom) {
        if (auto cap_layout = ctx.brushes->GetOrCreateTextLayout(
                TrZhEnC(L"输出设备", L"Output device"),
                caption_fmt,
                content_w,
                kSectionCaptionHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(content_x + 2.0f, dev_cap_y), cap_layout.Get(), text_secondary);
        }
    }

    if (devices_.empty()) {
        const float empty_y = m.devices_list_y - scroll_offset_y_;
        const RectF empty_rc = RectF::FromXYWH(content_x, empty_y, content_w, kRowHeightDip);
        if (empty_rc.bottom >= clip_top && empty_rc.top <= clip_bottom) {
            if (text_secondary != nullptr) {
                if (auto empty_layout = ctx.brushes->GetOrCreateTextLayout(
                        TrZhEnC(L"未检测到可用的音频输出设备", L"No audio output devices found"),
                        empty_fmt,
                        content_w - 16.0f,
                        kRowHeightDip,
                        true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(content_x + 8.0f, empty_y), empty_layout.Get(), text_secondary);
                }
            }
        }
    } else {
        for (size_t i = 0; i < devices_.size(); ++i) {
            const float row_y = m.devices_list_y +
                                static_cast<float>(i) * (kRowHeightDip + kRowGapDip) -
                                scroll_offset_y_;
            const RectF row_rc = RectF::FromXYWH(content_x, row_y, content_w, kRowHeightDip);
            if (row_rc.bottom < clip_top || row_rc.top > clip_bottom) {
                continue;
            }

            const AudioDeviceInfo& dev = devices_[i];
            const bool is_hovered = (hovered_hit_.has_value() &&
                                     hovered_hit_->kind == ViewportHitKind::OutputDeviceRow &&
                                     hovered_hit_->index == i);
            const bool is_pressed = (pressed_hit_.has_value() &&
                                     pressed_hit_->kind == ViewportHitKind::OutputDeviceRow &&
                                     pressed_hit_->index == i);

            qs_style::PaintFramelessRowBackground(
                ctx.dc, ctx.brushes, row_rc, dev.is_default, is_hovered, is_pressed, op, 6.0f);
            if (dev.is_default) {
                qs_style::PaintRowAccentIndicator(ctx.dc, ctx.brushes, row_rc, op);
            }
            if (IsKbFocusRingVisible() && kb_focus_hit_.has_value() &&
                kb_focus_hit_->kind == ViewportHitKind::OutputDeviceRow && kb_focus_hit_->index == i) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
            }

            const RectF icon_rc = RectF::FromXYWH(row_rc.left + 10.0f, row_rc.top, 22.0f, row_rc.Height());
            ID2D1SolidColorBrush* icon_br = (dev.is_default && accent_brush != nullptr)
                ? accent_brush
                : text_primary;
            if (icon_br != nullptr) {
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::AudioOutput, icon_rc, icon_br, 15.0f);
            }

            const float text_left = icon_rc.right + 8.0f;
            const float text_right = row_rc.right - (dev.is_default ? 32.0f : 10.0f);
            if (text_primary != nullptr && text_right > text_left) {
                if (auto name_layout = ctx.brushes->GetOrCreateTextLayout(
                        dev.friendly_name,
                        label_fmt,
                        text_right - text_left,
                        row_rc.Height(),
                        true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_left, row_rc.top),
                        name_layout.Get(),
                        text_primary);
                }
            }

            if (dev.is_default && accent_brush != nullptr) {
                const RectF check_rc = RectF::FromXYWH(row_rc.right - 28.0f, row_rc.top, 20.0f, row_rc.Height());
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, check_rc, accent_brush, 13.5f);
            }
        }
    }

    // ------------------------------------------------------------------------
    // Section 2: 输入设备（麦克风） (Input device / Microphone)
    // ------------------------------------------------------------------------
    if (m.show_capture_section) {
        const float cap_caption_y = m.capture_caption_y - scroll_offset_y_;
        if (text_secondary != nullptr &&
            cap_caption_y + kSectionCaptionHeightDip >= clip_top &&
            cap_caption_y <= clip_bottom) {
            if (auto cap_layout = ctx.brushes->GetOrCreateTextLayout(
                    TrZhEn(L"输入设备（麦克风）", L"Input device (Microphone)"),
                    caption_fmt,
                    content_w,
                    kSectionCaptionHeightDip,
                    true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(content_x + 2.0f, cap_caption_y),
                    cap_layout.Get(),
                    text_secondary);
            }
        }

        for (size_t i = 0; i < capture_devices_.size(); ++i) {
            const float row_y = m.capture_list_y +
                                static_cast<float>(i) * (kRowHeightDip + kRowGapDip) -
                                scroll_offset_y_;
            const RectF row_rc = RectF::FromXYWH(content_x, row_y, content_w, kRowHeightDip);
            if (row_rc.bottom < clip_top || row_rc.top > clip_bottom) {
                continue;
            }

            const AudioDeviceInfo& dev = capture_devices_[i];
            const bool is_hovered = (hovered_hit_.has_value() &&
                                     hovered_hit_->kind == ViewportHitKind::CaptureDeviceRow &&
                                     hovered_hit_->index == i);
            const bool is_pressed = (pressed_hit_.has_value() &&
                                     pressed_hit_->kind == ViewportHitKind::CaptureDeviceRow &&
                                     pressed_hit_->index == i);

            qs_style::PaintFramelessRowBackground(
                ctx.dc, ctx.brushes, row_rc, dev.is_default, is_hovered, is_pressed, op, 6.0f);
            if (dev.is_default) {
                qs_style::PaintRowAccentIndicator(ctx.dc, ctx.brushes, row_rc, op);
            }
            if (IsKbFocusRingVisible() && kb_focus_hit_.has_value() &&
                kb_focus_hit_->kind == ViewportHitKind::CaptureDeviceRow && kb_focus_hit_->index == i) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
            }

            const RectF icon_rc = RectF::FromXYWH(row_rc.left + 10.0f, row_rc.top, 22.0f, row_rc.Height());
            ID2D1SolidColorBrush* icon_br = (dev.is_default && accent_brush != nullptr)
                ? accent_brush
                : text_primary;
            if (icon_br != nullptr) {
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Microphone, icon_rc, icon_br, 15.0f);
            }

            const float text_left = icon_rc.right + 8.0f;
            const float text_right = row_rc.right - (dev.is_default ? 32.0f : 10.0f);
            if (text_primary != nullptr && text_right > text_left) {
                if (auto name_layout = ctx.brushes->GetOrCreateTextLayout(
                        dev.friendly_name,
                        label_fmt,
                        text_right - text_left,
                        row_rc.Height(),
                        true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_left, row_rc.top),
                        name_layout.Get(),
                        text_primary);
                }
            }

            if (dev.is_default && accent_brush != nullptr) {
                const RectF check_rc = RectF::FromXYWH(row_rc.right - 28.0f, row_rc.top, 20.0f, row_rc.Height());
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CheckMark, check_rc, accent_brush, 13.5f);
            }
        }
    }

    // ------------------------------------------------------------------------
    // Section 3: 应用音量合成器 (App volume mixer)
    // ------------------------------------------------------------------------
    const float app_cap_y = m.apps_caption_y - scroll_offset_y_;
    if (text_secondary != nullptr && app_cap_y + kSectionCaptionHeightDip >= clip_top && app_cap_y <= clip_bottom) {
        if (auto cap_layout = ctx.brushes->GetOrCreateTextLayout(
                TrZhEnC(L"应用音量合成器", L"App volume mixer"),
                caption_fmt,
                (std::max)(40.0f, content_w - 28.0f),
                kSectionCaptionHeightDip,
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(content_x + 2.0f, app_cap_y), cap_layout.Get(), text_secondary);
        }
    }

    if (app_sessions_.empty()) {
        const float empty_y = m.apps_list_y - scroll_offset_y_;
        const RectF empty_rc = RectF::FromXYWH(content_x, empty_y, content_w, kAppCardHeightDip);
        if (empty_rc.bottom >= clip_top && empty_rc.top <= clip_bottom) {
            if (text_secondary != nullptr) {
                if (auto empty_layout = ctx.brushes->GetOrCreateTextLayout(
                        TrZhEnC(L"当前没有发声的应用", L"No active audio apps"),
                        empty_fmt,
                        empty_rc.Width() - 16.0f,
                        empty_rc.Height(),
                        true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(empty_rc.left + 8.0f, empty_rc.top),
                        empty_layout.Get(),
                        text_secondary);
                }
            }
        }
        return;
    }

    float cursor_y = m.apps_list_y - scroll_offset_y_;
    for (size_t i = 0; i < app_sessions_.size(); ++i) {
        const AudioAppSessionInfo& session = app_sessions_[i];
        const bool is_expanded = IsSessionExpanded(session);
        const float card_h = GetAppCardHeight(session);
        const RectF card_rc = RectF::FromXYWH(content_x, cursor_y, content_w, card_h);
        cursor_y += card_h + kAppCardGapDip;

        const float card_paint_top = is_expanded ? (card_rc.top - 2.0f) : card_rc.top;
        if (card_rc.bottom < clip_top || card_paint_top > clip_bottom) {
            continue;
        }

        // Zero-jump fill-first soft card background when expanded (expands symmetrically into side margins)
        if (is_expanded) {
            ColorRgba bg = ctx.brushes->GetBrushColor(ThemeBrushRole::BgSurface);
            bg.a *= (is_dark_theme ? 0.52f : 0.62f) * op;
            if (auto* card_br = ctx.brushes->GetOrCreateSolidBrush(bg)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            card_rc.left - 6.0f,
                            card_rc.top - 2.0f,
                            card_rc.right + 6.0f,
                            card_rc.bottom),
                        8.0f,
                        8.0f),
                    card_br);
            }
        }

        // Top line (20 DIP): Icon + single-line ellipsized display_name + active dot + chevron toggle
        const float top_line_y = card_rc.top + 3.0f;
        const float left_inset = 2.0f;
        const RectF icon_rc = RectF::FromXYWH(card_rc.left + left_inset, top_line_y, 18.0f, kAppTopLineHeightDip);
        const FluentIconGlyph app_glyph = session.is_system_sounds
            ? FluentIconGlyph::AudioOutput
            : FluentIconGlyph::MusicNote;
        ID2D1SolidColorBrush* icon_br = session.is_active && accent_brush != nullptr
            ? accent_brush
            : text_secondary;
        if (icon_br != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, app_glyph, icon_rc, icon_br, 12.5f);
        }

        const bool has_expand_btn = !session.is_system_sounds;
        const float name_x = icon_rc.right + 6.0f;
        const float right_reserve = has_expand_btn
            ? (session.is_active ? 38.0f : 26.0f)
            : (session.is_active ? 22.0f : 10.0f);
        const float name_right = card_rc.right - right_reserve;
        if (text_primary != nullptr && name_right > name_x) {
            if (auto name_layout = ctx.brushes->GetOrCreateTextLayout(
                    session.display_name,
                    label_fmt,
                    name_right - name_x,
                    kAppTopLineHeightDip,
                    true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(name_x, top_line_y),
                    name_layout.Get(),
                    text_primary);
            }
        }

        // Small green active dot when audio session is actively playing (CircleFill glyph: zero FillEllipse curve tessellation)
        if (session.is_active) {
            ID2D1SolidColorBrush* dot_br = (success_brush != nullptr) ? success_brush : accent_brush;
            if (dot_br != nullptr) {
                const float dot_cx = has_expand_btn ? (card_rc.right - 30.0f) : (card_rc.right - 12.0f);
                const float dot_cy = top_line_y + kAppTopLineHeightDip * 0.5f;
                const RectF dot_rc = RectF::FromXYWH(dot_cx - 5.0f, dot_cy - 5.0f, 10.0f, 10.0f);
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::CircleFill, dot_rc, dot_br, 6.0f);
            }
        }

        // Sleek 22x22 chevron toggle button on right of app title row
        if (has_expand_btn) {
            const RectF chev_rc = GetAppExpandButtonRect(card_rc);
            const bool chev_hovered = hovered_hit_.has_value() &&
                                      hovered_hit_->kind == ViewportHitKind::AppExpandToggle &&
                                      hovered_hit_->index == i;
            const bool chev_pressed = pressed_hit_.has_value() &&
                                      pressed_hit_->kind == ViewportHitKind::AppExpandToggle &&
                                      pressed_hit_->index == i;
            const ColorRgba chev_bg = qs_style::ResolveSubtleHoverFill(
                is_dark_theme, chev_hovered, chev_pressed, op);
            if (chev_bg.a > 0.001f) {
                if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(chev_bg)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(chev_rc.left, chev_rc.top, chev_rc.right, chev_rc.bottom),
                            5.0f,
                            5.0f),
                        bg_br);
                }
            }
            ID2D1SolidColorBrush* chev_fg = (is_expanded || chev_hovered) && text_primary != nullptr
                ? text_primary
                : text_secondary;
            if (chev_fg != nullptr) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    is_expanded ? FluentIconGlyph::ChevronUp : FluentIconGlyph::ChevronDown,
                    chev_rc,
                    chev_fg,
                    10.5f);
            }
            if (IsKbFocusRingVisible() && kb_focus_hit_.has_value() &&
                kb_focus_hit_->kind == ViewportHitKind::AppExpandToggle && kb_focus_hit_->index == i) {
                qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, chev_rc, 5.0f, op);
            }
        }

        // Expanded per-app Output & Input frameless device routing rows
        if (is_expanded) {
            const float sep_y = LayoutEngine::SnapDipToPixel(card_rc.top + kAppCardHeightDip + 5.0f, ctx.dpi);
            if (ID2D1SolidColorBrush* sep_br = mod_brush(ThemeBrushRole::BorderSubtle, 0.48f)) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(card_rc.left + 2.0f, sep_y),
                    D2D1::Point2F(card_rc.right - 2.0f, sep_y),
                    sep_br,
                    1.0f);
            }

            auto paint_routing_row = [&](
                bool is_output,
                FluentIconGlyph row_glyph,
                std::wstring_view row_label,
                const std::wstring& dev_id) {
                const RectF row_rc = GetAppRoutingPillRect(card_rc, is_output);
                const ViewportHitKind row_kind = is_output
                    ? ViewportHitKind::AppOutputDevicePill
                    : ViewportHitKind::AppInputDevicePill;
                const bool row_hovered = hovered_hit_.has_value() &&
                                         hovered_hit_->kind == row_kind &&
                                         hovered_hit_->index == i;
                const bool row_pressed = pressed_hit_.has_value() &&
                                         pressed_hit_->kind == row_kind &&
                                         pressed_hit_->index == i;

                qs_style::PaintFramelessRowBackground(
                    ctx.dc, ctx.brushes, row_rc, false, row_hovered, row_pressed, op, 6.0f);
                if (IsKbFocusRingVisible() && kb_focus_hit_.has_value() &&
                    kb_focus_hit_->kind == row_kind && kb_focus_hit_->index == i) {
                    qs_style::DrawKeyboardFocusRing(ctx.dc, ctx.brushes, row_rc, 6.0f, op);
                }

                const bool has_custom_binding = !dev_id.empty();
                const RectF glyph_rc = RectF::FromXYWH(row_rc.left + 4.0f, row_rc.top, 16.0f, row_rc.Height());
                ID2D1SolidColorBrush* glyph_br = (has_custom_binding && accent_brush != nullptr)
                    ? accent_brush
                    : text_secondary;
                if (glyph_br != nullptr) {
                    ctx.brushes->DrawIconGlyph(ctx.dc, row_glyph, glyph_rc, glyph_br, 11.5f);
                }

                const float lbl_x = glyph_rc.right + 5.0f;
                const float lbl_w = 48.0f;
                if (text_secondary != nullptr) {
                    if (auto lbl_layout = ctx.brushes->GetOrCreateTextLayout(
                            row_label,
                            caption_fmt,
                            lbl_w,
                            row_rc.Height(),
                            true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(lbl_x, row_rc.top),
                            lbl_layout.Get(),
                            text_secondary);
                    }
                }

                const std::wstring dev_name = ResolveAssignedDeviceDisplayName(dev_id, is_output);
                const float val_left = lbl_x + lbl_w + 6.0f;
                const float val_right = row_rc.right - 20.0f;
                const float val_w = (std::max)(24.0f, val_right - val_left);
                ID2D1SolidColorBrush* val_br = (has_custom_binding && accent_brush != nullptr)
                    ? accent_brush
                    : text_primary;
                if (val_br != nullptr && pill_fmt != nullptr) {
                    if (auto val_layout = ctx.brushes->GetOrCreateTextLayout(
                            dev_name,
                            pill_fmt,
                            val_w,
                            row_rc.Height(),
                            true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(val_left, row_rc.top),
                            val_layout.Get(),
                            val_br);
                    }
                }

                if (text_secondary != nullptr) {
                    const RectF drop_rc = RectF::FromXYWH(
                        row_rc.right - 18.0f,
                        row_rc.top,
                        14.0f,
                        row_rc.Height());
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        FluentIconGlyph::ChevronDown,
                        drop_rc,
                        text_secondary,
                        8.5f);
                }
            };

            paint_routing_row(
                true,
                FluentIconGlyph::AudioOutput,
                TrZhEn(L"输出", L"Output"),
                session.assigned_output_device_id);
            paint_routing_row(
                false,
                FluentIconGlyph::Microphone,
                TrZhEn(L"输入", L"Input"),
                session.assigned_input_device_id);
        }
    }
}

void AudioOutputSubView::PaintScrollOverlay(const PaintContext& ctx) {
    if (!ctx.IsValid() || !scroll_viewport_) {
        return;
    }

    const float max_scroll = GetMaxScrollY();
    if (max_scroll <= 0.5f) {
        return;
    }

    const RectF vp = scroll_viewport_->GetLocalBounds();
    const SectionMetrics m = ComputeSectionMetrics();
    if (m.total_content_h <= 1.0f || vp.Height() <= 16.0f) {
        return;
    }

    const RectF track_rc = GetScrollbarTrackRectLocal();
    if (!ctx.clip_rect_dip.IsEmpty()) {
        const RectF vp_win = scroll_viewport_->GetWindowBounds();
        const RectF local_clip = ctx.clip_rect_dip.Offset(-vp_win.left, -vp_win.top);
        if (local_clip.right < track_rc.left - 2.0f) {
            return;
        }
    }

    scrollbar_.Paint(
        ctx,
        track_rc,
        m.total_content_h,
        vp.Height(),
        scroll_offset_y_,
        vp.right);
}

void AudioOutputSubView::HandleViewportHitClicked(ViewportHit hit) {
    if (hit.kind == ViewportHitKind::AppExpandToggle) {
        if (hit.index >= app_sessions_.size()) {
            return;
        }
        const auto& session = app_sessions_[hit.index];
        if (session.is_system_sounds) {
            return;
        }
        if (expanded_session_key_ == session.session_id) {
            expanded_session_key_.clear();
            NotifyContentHeightChangedIfNeeded();
        } else {
            expanded_session_key_ = session.session_id;
            NotifyContentHeightChangedIfNeeded();
            EnsureAppCardVisible(hit.index);
        }
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);
        LayoutSessionSliders();
        Invalidate();
        return;
    }

    if (hit.kind == ViewportHitKind::AppOutputDevicePill ||
        hit.kind == ViewportHitKind::AppInputDevicePill) {
        ShowAppDevicePickerMenu(hit.index, hit.kind == ViewportHitKind::AppOutputDevicePill);
        return;
    }

    if (hit.kind == ViewportHitKind::CaptureDeviceRow) {
        if (hit.index >= capture_devices_.size()) {
            return;
        }
        const AudioDeviceInfo target_device = capture_devices_[hit.index];
        if (ctx_.audioService != nullptr) {
            ctx_.audioService->SetDefaultCaptureDevice(target_device.id);
        }
        if (on_device_selected_) {
            on_device_selected_(target_device);
        }
        for (auto& d : capture_devices_) {
            d.is_default = (d.id == target_device.id);
        }
        Invalidate();
        return;
    }

    if (hit.index >= devices_.size()) {
        return;
    }

    const AudioDeviceInfo target_device = devices_[hit.index];
    bool switched = false;
    if (ctx_.audioService != nullptr) {
        switched = ctx_.audioService->SetDefaultAudioDevice(target_device.id);
    }

    if (on_device_selected_) {
        on_device_selected_(target_device);
    }

    RefreshAllFromService();

    // Keep immediate optimistic default selection while CoreAudio completes async switch
    if (switched) {
        for (auto& d : devices_) {
            d.is_default = (d.id == target_device.id);
        }
        Invalidate();
    }
}

void AudioOutputSubView::ShowAppDevicePickerMenu(size_t session_index, bool is_output) {
    if (!scroll_viewport_ || session_index >= app_sessions_.size() || ctx_.audioService == nullptr) {
        return;
    }
    const AudioAppSessionInfo& session = app_sessions_[session_index];
    if (session.is_system_sounds) {
        return;
    }

    WidgetHost* host = GetHost();
    const HWND owner_hwnd = (host != nullptr) ? host->GetHwnd() : nullptr;
    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(host);

    const RectF vp_local = scroll_viewport_->GetLocalBounds();
    const float content_x = kHorizontalPaddingDip;
    const float content_w = (std::max)(80.0f, vp_local.Width() - kHorizontalPaddingDip * 2.0f);
    const SectionMetrics m = ComputeSectionMetrics();
    float cursor_y = m.apps_list_y - scroll_offset_y_;
    for (size_t i = 0; i < session_index; ++i) {
        cursor_y += GetAppCardHeight(app_sessions_[i]) + kAppCardGapDip;
    }
    const RectF card_rc = RectF::FromXYWH(content_x, cursor_y, content_w, GetAppCardHeight(session));
    const RectF pill_rc = GetAppRoutingPillRect(card_rc, is_output);

    const uint32_t dpi = (host != nullptr) ? host->GetDpi() : kDefaultSystemDpi;
    const float menu_anchor_x = pill_rc.left + 72.0f;
    const PointF win_anchor_dip = scroll_viewport_->LocalToWindow(PointF{menu_anchor_x, pill_rc.bottom + 2.0f});
    POINT screen_pt{
        DipToPhysical(win_anchor_dip.x, dpi),
        DipToPhysical(win_anchor_dip.y, dpi),
    };
    if (owner_hwnd != nullptr) {
        ::ClientToScreen(owner_hwnd, &screen_pt);
    } else {
        ::GetCursorPos(&screen_pt);
    }

    const std::wstring session_key = session.session_id;
    const std::wstring current_assigned =
        is_output ? session.assigned_output_device_id : session.assigned_input_device_id;
    const std::weak_ptr<bool> alive_weak = lifetime_token_;
    AudioEndpointService* audio_svc = ctx_.audioService;

    auto make_select_handler = [this, alive_weak, audio_svc, session_key, is_output](std::wstring target_dev_id) {
        return [this, alive_weak, audio_svc, session_key, is_output, target_dev_id]() {
            if (audio_svc != nullptr) {
                if (is_output) {
                    audio_svc->SetAppOutputDevice(session_key, target_dev_id);
                } else {
                    audio_svc->SetAppInputDevice(session_key, target_dev_id);
                }
            }
            if (alive_weak.expired()) {
                return;
            }
            for (auto& s : app_sessions_) {
                if (s.session_id == session_key) {
                    if (is_output) {
                        s.assigned_output_device_id = target_dev_id;
                    } else {
                        s.assigned_input_device_id = target_dev_id;
                    }
                    break;
                }
            }
            Invalidate();
        };
    };

    std::vector<ui::PopupMenuItem> items;
    const auto& dev_list = is_output ? devices_ : capture_devices_;
    items.reserve(dev_list.size() + 2);

    ui::PopupMenuItem def_item{};
    def_item.label = std::wstring(TrZhEn(L"默认", L"Default"));
    def_item.is_radio_check = true;
    def_item.is_checked = current_assigned.empty();
    def_item.on_invoke = make_select_handler(L"");
    items.push_back(std::move(def_item));

    if (!dev_list.empty()) {
        items.push_back(ui::PopupMenuItem::Separator());
        for (const auto& dev : dev_list) {
            ui::PopupMenuItem item{};
            item.label = dev.friendly_name;
            item.is_radio_check = true;
            item.is_checked = (!current_assigned.empty() && current_assigned == dev.id);
            item.on_invoke = make_select_handler(dev.id);
            items.push_back(std::move(item));
        }
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = PointI{screen_pt.x, screen_pt.y};
    placement.min_width_dip = (std::max)(180.0f, pill_rc.Width() - 72.0f);
    placement.max_width_dip = 300.0f;
    placement.dismiss_other_flyouts = false;
    if (owner_hwnd != nullptr) {
        placement.monitor = ::MonitorFromWindow(owner_hwnd, MONITOR_DEFAULTTONEAREST);
    }

    (void)popup.ShowWithPlacement(owner_hwnd, placement, std::move(items));
}

void AudioOutputSubView::HandleOutputVolumeChanged(float value) {
    const int32_t pct = std::clamp(static_cast<int32_t>(std::lround(value)), 0, 100);
    output_volume_percent_ = pct;
    bool should_unmute = false;
    if (pct > 0 && is_output_muted_) {
        is_output_muted_ = false;
        should_unmute = true;
    }
    if (output_volume_slider_) {
        output_volume_slider_->SetMutedAppearance(
            is_output_muted_ || pct <= 0 || !has_output_endpoint_);
        output_volume_slider_->SetLeadingIcon(
            SelectOutputVolumeGlyph(pct, is_output_muted_, has_output_endpoint_),
            has_output_endpoint_);
        output_volume_slider_->SetLeadingIconTooltip(
            is_output_muted_ ? TrZhEnC(L"取消静音", L"Unmute") : TrZhEnC(L"静音", L"Mute"));
    }
    if (ctx_.audioService != nullptr) {
        if (should_unmute) {
            ctx_.audioService->SetMuted(false, /*suppressOsd=*/true);
        }
        ctx_.audioService->SetVolumePercent(pct, /*suppressOsd=*/true);
    }
}

void AudioOutputSubView::HandleOutputMuteToggled() {
    if (!has_output_endpoint_) {
        return;
    }
    is_output_muted_ = !is_output_muted_;
    if (output_volume_slider_) {
        output_volume_slider_->SetMutedAppearance(is_output_muted_);
        output_volume_slider_->SetLeadingIcon(
            SelectOutputVolumeGlyph(output_volume_percent_, is_output_muted_, has_output_endpoint_),
            has_output_endpoint_);
        output_volume_slider_->SetLeadingIconTooltip(
            is_output_muted_
                ? TrZhEnC(L"取消静音", L"Unmute")
                : TrZhEnC(L"静音", L"Mute"));
    }
    if (ctx_.audioService != nullptr) {
        ctx_.audioService->SetMuted(is_output_muted_, /*suppressOsd=*/true);
    }
}

void AudioOutputSubView::HandleMicVolumeChanged(float value) {
    const int32_t pct = std::clamp(static_cast<int32_t>(std::lround(value)), 0, 100);
    mic_volume_percent_ = pct;
    bool should_unmute = false;
    if (pct > 0 && is_mic_muted_) {
        is_mic_muted_ = false;
        should_unmute = true;
        if (mic_volume_slider_) {
            mic_volume_slider_->SetMutedAppearance(false);
            mic_volume_slider_->SetLeadingIcon(FluentIconGlyph::Microphone, true);
            mic_volume_slider_->SetLeadingIconTooltip(
                TrZhEnC(L"麦克风静音", L"Mute microphone"));
        }
    }
    if (ctx_.audioService != nullptr) {
        if (should_unmute) {
            ctx_.audioService->SetMicMuted(false);
        }
        ctx_.audioService->SetMicVolumePercent(pct);
    }
}

void AudioOutputSubView::HandleMicMuteToggled() {
    is_mic_muted_ = !is_mic_muted_;
    if (mic_volume_slider_) {
        mic_volume_slider_->SetMutedAppearance(is_mic_muted_);
        mic_volume_slider_->SetLeadingIcon(
            is_mic_muted_ ? FluentIconGlyph::MicOff : FluentIconGlyph::Microphone,
            true);
        mic_volume_slider_->SetLeadingIconTooltip(
            is_mic_muted_
                ? TrZhEnC(L"取消麦克风静音", L"Unmute microphone")
                : TrZhEnC(L"麦克风静音", L"Mute microphone"));
    }
    if (ctx_.audioService != nullptr) {
        ctx_.audioService->SetMicMuted(is_mic_muted_);
    }
}

void AudioOutputSubView::HandleSessionVolumeChanged(
    const std::wstring& session_id,
    SliderControl* slider,
    float value) {
    const int32_t pct = std::clamp(static_cast<int32_t>(std::lround(value)), 0, 100);
    bool should_unmute = false;

    for (auto& session : app_sessions_) {
        if (session.session_id == session_id) {
            session.volume_percent = pct;
            if (pct > 0 && session.is_muted) {
                session.is_muted = false;
                should_unmute = true;
            }
            break;
        }
    }

    if (should_unmute && slider != nullptr) {
        slider->SetMutedAppearance(false);
        slider->SetLeadingIcon(FluentIconGlyph::Volume2, true);
    }

    if (ctx_.audioService != nullptr) {
        if (should_unmute) {
            ctx_.audioService->SetAppSessionMuted(session_id, false);
        }
        ctx_.audioService->SetAppSessionVolumePercent(session_id, pct);
    }
}

void AudioOutputSubView::HandleSessionMuteToggled(
    const std::wstring& session_id,
    SliderControl* slider) {
    for (auto& session : app_sessions_) {
        if (session.session_id == session_id) {
            session.is_muted = !session.is_muted;
            if (slider != nullptr) {
                slider->SetMutedAppearance(session.is_muted);
                slider->SetLeadingIcon(
                    session.is_muted ? FluentIconGlyph::VolumeMute : FluentIconGlyph::Volume2,
                    true);
            }
            break;
        }
    }

    if (ctx_.audioService != nullptr) {
        ctx_.audioService->ToggleAppSessionMute(session_id);
    }
}

void AudioOutputSubView::ScrollByWheelDelta(
    float wheel_delta,
    int16_t raw_wheel_delta,
    std::optional<PointF> viewport_cursor_pt) {
    const float max_scroll = GetMaxScrollY();
    if (max_scroll <= 0.5f || std::abs(wheel_delta) <= 0.01f) {
        return;
    }

    const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
        20.0f, GetViewportHeightDip());
    smooth_scroll_.HandleWheel(
        this,
        scroll_offset_y_,
        max_scroll,
        wheel_delta,
        notch_dist,
        [this, viewport_cursor_pt](float new_y) {
            if (std::abs(new_y - scroll_offset_y_) > 0.05f) {
                scroll_offset_y_ = new_y;
                LayoutSessionSliders();
                if (viewport_cursor_pt.has_value()) {
                    hovered_hit_ = HitTestViewport(*viewport_cursor_pt);
                }
                if (scroll_viewport_) {
                    scroll_viewport_->Invalidate();
                } else {
                    Invalidate();
                }
            }
        },
        raw_wheel_delta);
}

void AudioOutputSubView::EnsureDeviceRowVisible(ViewportHit hit) {
    const SectionMetrics m = ComputeSectionMetrics();
    float row_top = 0.0f;
    if (hit.kind == ViewportHitKind::OutputDeviceRow) {
        if (hit.index >= devices_.size()) {
            return;
        }
        row_top = m.devices_list_y + static_cast<float>(hit.index) * (kRowHeightDip + kRowGapDip);
    } else if (hit.kind == ViewportHitKind::CaptureDeviceRow) {
        if (!m.show_capture_section || hit.index >= capture_devices_.size()) {
            return;
        }
        row_top = m.capture_list_y + static_cast<float>(hit.index) * (kRowHeightDip + kRowGapDip);
    } else {
        return;
    }

    const float row_bottom = row_top + kRowHeightDip;
    const float vp_h = GetViewportHeightDip();

    float next_scroll = scroll_offset_y_;
    if (row_top < next_scroll + 4.0f) {
        next_scroll = (std::max)(0.0f, row_top - 4.0f);
    } else if (row_bottom > next_scroll + vp_h - 4.0f) {
        next_scroll = row_bottom - vp_h + 4.0f;
    }
    next_scroll = std::clamp(next_scroll, 0.0f, GetMaxScrollY());
    if (std::abs(next_scroll - scroll_offset_y_) > 0.1f) {
        scroll_offset_y_ = next_scroll;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
        LayoutSessionSliders();
    }
}

void AudioOutputSubView::EnsureAppCardVisible(size_t session_index) {
    if (session_index >= app_sessions_.size()) {
        return;
    }
    const SectionMetrics m = ComputeSectionMetrics();
    float card_top = m.apps_list_y;
    for (size_t i = 0; i < session_index; ++i) {
        card_top += GetAppCardHeight(app_sessions_[i]) + kAppCardGapDip;
    }
    const float card_bottom = card_top + GetAppCardHeight(app_sessions_[session_index]);
    const float vp_h = GetViewportHeightDip();

    float next_scroll = scroll_offset_y_;
    if (card_top < next_scroll + 4.0f) {
        next_scroll = (std::max)(0.0f, card_top - 4.0f);
    } else if (card_bottom > next_scroll + vp_h - 4.0f) {
        next_scroll = card_bottom - vp_h + 4.0f;
    }
    next_scroll = std::clamp(next_scroll, 0.0f, GetMaxScrollY());
    if (std::abs(next_scroll - scroll_offset_y_) > 0.1f) {
        scroll_offset_y_ = next_scroll;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    }
}

void AudioOutputSubView::OnMouseWheel(MouseEvent& event) {
    const float max_scroll = GetMaxScrollY();
    if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
        ScrollByWheelDelta(event.wheel_delta, event.raw_wheel_delta, std::nullopt);
        event.handled = true;
    }
}

void AudioOutputSubView::OnFocusGained() {
    EnsureValidKbFocus();
    Invalidate();
}

void AudioOutputSubView::OnFocusLost() {
    Invalidate();
}

bool AudioOutputSubView::IsKbFocusRingVisible() const noexcept {
    return IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
}

bool AudioOutputSubView::IsViewportHitValid(ViewportHit hit) const noexcept {
    switch (hit.kind) {
        case ViewportHitKind::OutputDeviceRow:
            return hit.index < devices_.size();
        case ViewportHitKind::CaptureDeviceRow:
            return ShouldShowCaptureSection() && hit.index < capture_devices_.size();
        case ViewportHitKind::AppExpandToggle:
            return hit.index < app_sessions_.size() && !app_sessions_[hit.index].is_system_sounds;
        case ViewportHitKind::AppOutputDevicePill:
        case ViewportHitKind::AppInputDevicePill:
            return hit.index < app_sessions_.size() && IsSessionExpanded(app_sessions_[hit.index]);
        default:
            return false;
    }
}

void AudioOutputSubView::ScrollContentBandIntoView(float content_top, float content_h) {
    const float vp_h = GetViewportHeightDip();
    if (vp_h <= 1.0f) {
        return;
    }
    const float top_in_vp = content_top - scroll_offset_y_;
    const float bottom_in_vp = top_in_vp + content_h;
    float target = scroll_offset_y_;
    if (bottom_in_vp > vp_h - 4.0f) {
        target = scroll_offset_y_ + (bottom_in_vp - (vp_h - 4.0f));
    } else if (top_in_vp < 4.0f) {
        target = scroll_offset_y_ - (4.0f - top_in_vp);
    }
    const float clamped = std::clamp(target, 0.0f, GetMaxScrollY());
    if (std::abs(clamped - scroll_offset_y_) > 0.25f) {
        scroll_offset_y_ = clamped;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_);
    }
    LayoutSessionSliders();
}

void AudioOutputSubView::EnsureValidKbFocus() noexcept {
    if (kb_focus_hit_.has_value() && IsViewportHitValid(*kb_focus_hit_)) {
        return;
    }
    if (!devices_.empty()) {
        size_t def_idx = 0;
        for (size_t i = 0; i < devices_.size(); ++i) {
            if (devices_[i].is_default) {
                def_idx = i;
                break;
            }
        }
        kb_focus_hit_ = ViewportHit{ViewportHitKind::OutputDeviceRow, def_idx};
        return;
    }
    if (ShouldShowCaptureSection() && !capture_devices_.empty()) {
        size_t def_idx = 0;
        for (size_t i = 0; i < capture_devices_.size(); ++i) {
            if (capture_devices_[i].is_default) {
                def_idx = i;
                break;
            }
        }
        kb_focus_hit_ = ViewportHit{ViewportHitKind::CaptureDeviceRow, def_idx};
        return;
    }
    kb_focus_hit_.reset();
}

void AudioOutputSubView::FocusViewportHit(ViewportHit hit, bool from_kb) {
    if (!IsViewportHitValid(hit)) {
        return;
    }
    kb_focus_hit_ = hit;
    if (hit.kind == ViewportHitKind::OutputDeviceRow || hit.kind == ViewportHitKind::CaptureDeviceRow) {
        EnsureDeviceRowVisible(hit);
    } else {
        EnsureAppCardVisible(hit.index);
    }
    RequestFocus(from_kb);
    Invalidate();
}

void AudioOutputSubView::OnKeyDown(KeyEvent& event) {
    if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
        if (on_back_requested_) {
            on_back_requested_();
        }
        event.handled = true;
        return;
    }

    Widget* cur_focus = (GetHost() != nullptr) ? GetHost()->GetFocusedWidget() : nullptr;
    const SectionMetrics m = ComputeSectionMetrics();
    const size_t output_count = devices_.size();
    const size_t capture_count = m.show_capture_section ? capture_devices_.size() : 0;

    if (event.virtual_key == VK_TAB) {
        struct Stop {
            Widget* widget{nullptr};
            std::optional<ViewportHit> hit{};
            bool has_band{false};
            float band_y{0.0f};
            float band_h{0.0f};
        };
        std::vector<Stop> stops;
        if (back_btn_ && back_btn_->IsVisible() && back_btn_->IsEnabled()) {
            stops.push_back({back_btn_.get()});
        }
        if (refresh_btn_ && refresh_btn_->IsVisible() && refresh_btn_->IsEnabled()) {
            stops.push_back({refresh_btn_.get()});
        }
        if (output_count > 0) {
            size_t out_idx = 0;
            if (kb_focus_hit_.has_value() &&
                kb_focus_hit_->kind == ViewportHitKind::OutputDeviceRow &&
                kb_focus_hit_->index < output_count) {
                out_idx = kb_focus_hit_->index;
            } else {
                for (size_t i = 0; i < output_count; ++i) {
                    if (devices_[i].is_default) { out_idx = i; break; }
                }
            }
            stops.push_back({nullptr, ViewportHit{ViewportHitKind::OutputDeviceRow, out_idx}});
        }
        if (m.show_output_slider && output_volume_slider_ && output_volume_slider_->IsEnabled()) {
            stops.push_back({output_volume_slider_.get(), std::nullopt, true, m.output_slider_row_y, kAppSliderHeightDip});
        }
        if (capture_count > 0) {
            size_t cap_idx = 0;
            if (kb_focus_hit_.has_value() &&
                kb_focus_hit_->kind == ViewportHitKind::CaptureDeviceRow &&
                kb_focus_hit_->index < capture_count) {
                cap_idx = kb_focus_hit_->index;
            } else {
                for (size_t i = 0; i < capture_count; ++i) {
                    if (capture_devices_[i].is_default) { cap_idx = i; break; }
                }
            }
            stops.push_back({nullptr, ViewportHit{ViewportHitKind::CaptureDeviceRow, cap_idx}});
        }
        if (m.show_capture_section && m.show_mic_slider && mic_volume_slider_ && mic_volume_slider_->IsEnabled()) {
            stops.push_back({mic_volume_slider_.get(), std::nullopt, true, m.mic_slider_row_y, kAppSliderHeightDip});
        }
        if (reset_apps_btn_ && reset_apps_btn_->IsEnabled()) {
            stops.push_back({reset_apps_btn_.get(), std::nullopt, true, m.apps_caption_y, kSectionCaptionHeightDip});
        }
        float app_y = m.apps_list_y;
        for (size_t i = 0; i < app_sessions_.size(); ++i) {
            const auto& sess = app_sessions_[i];
            const float card_h = GetAppCardHeight(sess);
            if (!sess.is_system_sounds) {
                stops.push_back({nullptr, ViewportHit{ViewportHitKind::AppExpandToggle, i}});
            }
            auto it = session_sliders_.find(sess.session_id);
            if (it != session_sliders_.end() && it->second && it->second->IsEnabled()) {
                stops.push_back({it->second.get(), std::nullopt, true, app_y, card_h});
            }
            if (IsSessionExpanded(sess)) {
                stops.push_back({nullptr, ViewportHit{ViewportHitKind::AppOutputDevicePill, i}});
                stops.push_back({nullptr, ViewportHit{ViewportHitKind::AppInputDevicePill, i}});
            }
            app_y += card_h + kAppCardGapDip;
        }

        if (!stops.empty()) {
            const bool forward = !HasKeyModifier(event.modifiers, KeyModifiers::Shift);
            size_t next_pos = forward ? 0 : (stops.size() - 1);
            for (size_t i = 0; i < stops.size(); ++i) {
                const bool match = (stops[i].widget != nullptr)
                    ? (cur_focus == stops[i].widget)
                    : (cur_focus == this && kb_focus_hit_.has_value() && stops[i].hit.has_value() &&
                       kb_focus_hit_->kind == stops[i].hit->kind &&
                       (kb_focus_hit_->kind == ViewportHitKind::OutputDeviceRow ||
                        kb_focus_hit_->kind == ViewportHitKind::CaptureDeviceRow ||
                        kb_focus_hit_->index == stops[i].hit->index));
                if (match) {
                    next_pos = forward ? ((i + 1) % stops.size()) : ((i + stops.size() - 1) % stops.size());
                    break;
                }
            }
            const Stop& dst = stops[next_pos];
            if (dst.widget != nullptr) {
                if (dst.has_band) {
                    ScrollContentBandIntoView(dst.band_y, dst.band_h);
                }
                dst.widget->RequestFocus(true);
            } else if (dst.hit.has_value()) {
                FocusViewportHit(*dst.hit, true);
            }
        }
        event.handled = true;
        return;
    }

    // Header / reset button arrow handoff: transfer real focus cleanly!
    if (cur_focus == back_btn_.get() || cur_focus == refresh_btn_.get() || cur_focus == reset_apps_btn_.get()) {
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            if (cur_focus == back_btn_.get() && refresh_btn_ && refresh_btn_->IsVisible() && refresh_btn_->IsEnabled()) {
                refresh_btn_->RequestFocus(true);
            } else if (cur_focus == refresh_btn_.get() && back_btn_ && back_btn_->IsVisible() && back_btn_->IsEnabled()) {
                back_btn_->RequestFocus(true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_DOWN) {
            if (cur_focus == reset_apps_btn_.get()) {
                if (!app_sessions_.empty()) {
                    if (!app_sessions_[0].is_system_sounds) {
                        FocusViewportHit(ViewportHit{ViewportHitKind::AppExpandToggle, 0}, true);
                    } else if (auto it = session_sliders_.find(app_sessions_[0].session_id);
                               it != session_sliders_.end() && it->second) {
                        ScrollContentBandIntoView(m.apps_list_y, GetAppCardHeight(app_sessions_[0]));
                        it->second->RequestFocus(true);
                    }
                }
            } else if (output_count > 0) {
                FocusViewportHit(ViewportHit{ViewportHitKind::OutputDeviceRow, 0}, true);
            } else if (capture_count > 0) {
                FocusViewportHit(ViewportHit{ViewportHitKind::CaptureDeviceRow, 0}, true);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP) {
            if (cur_focus == reset_apps_btn_.get()) {
                if (m.show_capture_section && m.show_mic_slider && mic_volume_slider_) {
                    ScrollContentBandIntoView(m.mic_slider_row_y, kAppSliderHeightDip);
                    mic_volume_slider_->RequestFocus(true);
                } else if (capture_count > 0) {
                    FocusViewportHit(ViewportHit{ViewportHitKind::CaptureDeviceRow, capture_count - 1}, true);
                } else if (output_count > 0) {
                    FocusViewportHit(ViewportHit{ViewportHitKind::OutputDeviceRow, output_count - 1}, true);
                }
            }
            event.handled = true;
            return;
        }
        return;
    }

    // Do not intercept keys meant for focused sliders!
    if (cur_focus != nullptr && cur_focus != this) {
        return;
    }

    // Build flat custom navigable list for Up/Down/Home/End inside AudioOutputSubView
    std::vector<ViewportHit> nav_hits;
    for (size_t i = 0; i < output_count; ++i) {
        nav_hits.push_back({ViewportHitKind::OutputDeviceRow, i});
    }
    for (size_t i = 0; i < capture_count; ++i) {
        nav_hits.push_back({ViewportHitKind::CaptureDeviceRow, i});
    }
    for (size_t i = 0; i < app_sessions_.size(); ++i) {
        if (!app_sessions_[i].is_system_sounds) {
            nav_hits.push_back({ViewportHitKind::AppExpandToggle, i});
        }
        if (IsSessionExpanded(app_sessions_[i])) {
            nav_hits.push_back({ViewportHitKind::AppOutputDevicePill, i});
            nav_hits.push_back({ViewportHitKind::AppInputDevicePill, i});
        }
    }
    if (nav_hits.empty()) {
        return;
    }

    if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
        event.virtual_key == VK_HOME || event.virtual_key == VK_END ||
        event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT) {
        const bool had_kb = (cur_focus == this && GetHost() != nullptr &&
                             GetHost()->IsFocusFromKeyboard() && kb_focus_hit_.has_value());
        size_t cur_pos = 0;
        bool found = false;
        if (kb_focus_hit_.has_value()) {
            for (size_t i = 0; i < nav_hits.size(); ++i) {
                if (nav_hits[i] == *kb_focus_hit_) {
                    cur_pos = i;
                    found = true;
                    break;
                }
            }
        }
        size_t next_pos = 0;
        if (event.virtual_key == VK_HOME) {
            next_pos = 0;
        } else if (event.virtual_key == VK_END) {
            next_pos = nav_hits.size() - 1;
        } else if (event.virtual_key == VK_PRIOR) {
            next_pos = (found && cur_pos > 4) ? (cur_pos - 4) : 0;
        } else if (event.virtual_key == VK_NEXT) {
            next_pos = found ? (std::min)(nav_hits.size() - 1, cur_pos + 4) : 0;
        } else if (event.virtual_key == VK_UP) {
            if (!had_kb || !found) {
                next_pos = nav_hits.size() - 1;
            } else if (cur_pos == 0) {
                if (back_btn_ && back_btn_->IsVisible() && back_btn_->IsEnabled()) {
                    back_btn_->RequestFocus(true);
                }
                event.handled = true;
                return;
            } else {
                next_pos = cur_pos - 1;
            }
        } else { // VK_DOWN
            if (!had_kb || !found) {
                next_pos = 0;
            } else {
                next_pos = (std::min)(nav_hits.size() - 1, cur_pos + 1);
            }
        }
        FocusViewportHit(nav_hits[next_pos], true);
        event.handled = true;
        return;
    }

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) &&
        cur_focus == this && kb_focus_hit_.has_value() && IsViewportHitValid(*kb_focus_hit_)) {
        if (auto* host = GetHost()) host->SetFocusFromKeyboard(true);
        HandleViewportHitClicked(*kb_focus_hit_);
        event.handled = true;
    }
}

} // namespace liteshell::modules
