#pragma once

#include "os/pch.h"
#include "os/services/AudioEndpointService.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/ScrollBarControl.h"
#include "ui/controls/SliderControl.h"

namespace liteshell::modules {

// ============================================================================
// Unified Sound Output & Per-App Volume Mixer Inline Sub-View
// - Apple-Bento Fill-first design (FillRoundedRectangle only,
//   zero DrawRoundedRectangle on list items/cards, zero nested PushLayer)
// - Section 1: Active audio output endpoints (speakers, headphones, HDMI, etc.)
// - Section 2: Per-app CoreAudio volume mixer with Capsule SliderControl rows
// ============================================================================

class AudioOutputSubView : public Widget {
public:
    using BackRequestedCallback = std::function<void()>;
    using DeviceSelectedCallback = std::function<void(const AudioDeviceInfo& device)>;
    using ContentHeightChangedCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kRowHeightDip = 36.0f;
    inline static constexpr float kRowGapDip = 4.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kSectionCaptionHeightDip = 20.0f;
    inline static constexpr float kSectionCaptionGapDip = 4.0f;
    inline static constexpr float kSectionGapDip = 12.0f;
    inline static constexpr float kAppCardHeightDip = 54.0f;
    inline static constexpr float kAppRoutingRowHeightDip = 28.0f;
    inline static constexpr float kAppRoutingRowGapDip = 2.0f;
    inline static constexpr float kAppOptionRowHeightDip = 30.0f;
    inline static constexpr float kAppOptionRowGapDip = 2.0f;
    inline static constexpr float kAppRoutingHintHeightDip = 18.0f;
    inline static constexpr float kAppCardGapDip = 6.0f;
    inline static constexpr float kAppTopLineHeightDip = 20.0f;
    inline static constexpr float kAppSliderHeightDip = 26.0f;
    inline static constexpr float kContentTopPaddingDip = 8.0f;
    inline static constexpr float kContentBottomPaddingDip = 8.0f;

    AudioOutputSubView();
    ~AudioOutputSubView() override = default;

    void Initialize(const ShellHostContext& ctx);
    void SetSliderStyle(ui::SliderVisualStyle style);
    void SetDevices(const std::vector<AudioDeviceInfo>& devices);
    void SetOutputState(
        std::vector<os::AudioDeviceInfo> devices,
        bool has_output_endpoint,
        bool is_output_muted,
        int32_t output_volume_percent);
    void SetCaptureState(
        std::vector<os::AudioDeviceInfo> capture_devices,
        bool has_capture_endpoint,
        bool is_mic_muted,
        int32_t mic_volume_percent);
    void SetAppSessions(const std::vector<AudioAppSessionInfo>& sessions);
    void UpdatePeakMeters(const os::AudioPeakMeterSnapshot& peaks);
    void RefreshDevicesFromService();
    void RefreshAllFromService();
    void OnSubViewShown();
    void OnSubViewHidden();

    [[nodiscard]] bool IsDraggingOutputVolumeSlider() const noexcept {
        return output_volume_slider_ != nullptr && output_volume_slider_->IsDraggingThumb();
    }
    [[nodiscard]] float GetDesiredHeightDip() const noexcept;

    void SetOnBackRequested(BackRequestedCallback callback) {
        on_back_requested_ = std::move(callback);
    }
    void SetOnDeviceSelected(DeviceSelectedCallback callback) {
        on_device_selected_ = std::move(callback);
    }
    void SetOnContentHeightChanged(ContentHeightChangedCallback callback) {
        on_content_height_changed_ = std::move(callback);
    }

    // Widget overrides
    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnKeyDown(KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    class ContentViewport;

    enum class ViewportHitKind : uint8_t {
        OutputDeviceRow = 0,
        CaptureDeviceRow = 1,
        AppExpandToggle = 2,
        AppOutputDevicePill = 3,
        AppInputDevicePill = 4,
        AppOutputOptionRow = 5,
        AppInputOptionRow = 6,
    };

    enum class ExpandedRoutingPicker : uint8_t {
        None = 0,
        Output = 1,
        Input = 2,
    };

    struct ViewportHit {
        ViewportHitKind kind = ViewportHitKind::OutputDeviceRow;
        size_t index = 0;
        size_t sub_index = 0; // For App*OptionRow: 0 = Default, 1..N = device index + 1

        bool operator==(const ViewportHit&) const noexcept = default;
    };

    struct AppRoutingLayout {
        RectF output_pill_rc{};
        RectF input_pill_rc{};
        float options_top_y = 0.0f;
        size_t option_count = 0;
        bool options_are_output = true;
        RectF hint_rc{};
        float total_panel_h = 0.0f;
    };

    struct SectionMetrics {
        float devices_caption_y = 0.0f;
        float devices_list_y = 0.0f;
        float devices_list_h = 0.0f;
        bool show_output_slider = false;
        float output_slider_row_y = 0.0f;
        float output_slider_row_h = 0.0f;
        bool show_capture_section = false;
        float capture_caption_y = 0.0f;
        float capture_list_y = 0.0f;
        float capture_list_h = 0.0f;
        bool show_mic_slider = false;
        float mic_slider_row_y = 0.0f;
        float mic_slider_row_h = 0.0f;
        float apps_caption_y = 0.0f;
        float apps_list_y = 0.0f;
        float apps_list_h = 0.0f;
        float total_content_h = 0.0f;
    };

    [[nodiscard]] bool ShouldShowOutputSlider() const noexcept {
        return has_output_endpoint_ || !devices_.empty();
    }
    [[nodiscard]] bool ShouldShowCaptureSection() const noexcept {
        return has_capture_endpoint_ || !capture_devices_.empty();
    }
    [[nodiscard]] bool IsSessionExpanded(const AudioAppSessionInfo& session) const noexcept {
        return !session.is_system_sounds &&
               !expanded_session_key_.empty() &&
               session.session_id == expanded_session_key_;
    }
    [[nodiscard]] AppRoutingLayout ComputeAppRoutingLayout(
        const RectF& card_rc,
        const AudioAppSessionInfo& session) const noexcept;
    [[nodiscard]] float GetAppCardHeight(const AudioAppSessionInfo& session) const noexcept;
    [[nodiscard]] static FluentIconGlyph SelectOutputVolumeGlyph(
        int32_t volume_percent,
        bool is_muted,
        bool has_endpoint) noexcept;
    [[nodiscard]] SectionMetrics ComputeSectionMetrics() const noexcept;
    [[nodiscard]] float GetViewportHeightDip() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] RectF GetScrollbarTrackRectLocal() const noexcept;
    [[nodiscard]] RectF GetAppExpandButtonRect(const RectF& card_rc) const noexcept;
    [[nodiscard]] RectF GetAppRoutingPillRect(
        const RectF& card_rc,
        const AudioAppSessionInfo& session,
        bool is_output) const noexcept;
    [[nodiscard]] RectF GetAppRoutingOptionRect(
        const RectF& card_rc,
        const AudioAppSessionInfo& session,
        size_t option_index) const noexcept;
    [[nodiscard]] std::optional<ViewportHit> HitTestViewport(PointF viewport_local_pt) const noexcept;
    [[nodiscard]] RectF GetViewportHitRectLocal(ViewportHit hit) const noexcept;
    [[nodiscard]] std::wstring GetViewportTooltipAt(PointF viewport_local_pt) const;
    [[nodiscard]] std::wstring ResolveAssignedDeviceDisplayName(
        const std::wstring& mm_device_id,
        bool is_output) const;

    void NotifyContentHeightChangedIfNeeded();

    void HandleViewportHitClicked(ViewportHit hit);
    void HandleOutputVolumeChanged(float value);
    void HandleOutputMuteToggled();
    void HandleMicVolumeChanged(float value);
    void HandleMicMuteToggled();
    void HandleSessionVolumeChanged(const std::wstring& session_id, SliderControl* slider, float value);
    void HandleSessionMuteToggled(const std::wstring& session_id, SliderControl* slider);
    void ApplyAppRoutingSelection(size_t session_index, bool is_output, size_t option_index);
    void ScrollByWheelDelta(float wheel_delta, int16_t raw_wheel_delta, std::optional<PointF> viewport_cursor_pt);
    void EnsureDeviceRowVisible(ViewportHit hit);
    void EnsureAppCardVisible(size_t session_index);
    void ScrollContentBandIntoView(float content_top, float content_h);
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    [[nodiscard]] bool IsViewportHitValid(ViewportHit hit) const noexcept;
    void EnsureValidKbFocus() noexcept;
    void FocusViewportHit(ViewportHit hit, bool from_kb = true);
    void ApplyStyleToSlider(SliderControl* slider) const;
    void SyncOutputSliderVisuals();
    void SyncMicSliderVisuals();
    void SyncSessionSliders();
    void LayoutSessionSliders();
    void PaintScrollableContent(const PaintContext& ctx);
    void PaintScrollOverlay(const PaintContext& ctx);

    ShellHostContext ctx_{};
    std::shared_ptr<bool> lifetime_token_ = std::make_shared<bool>(true);
    std::vector<AudioDeviceInfo> devices_;
    bool has_output_endpoint_ = false;
    bool is_output_muted_ = false;
    int32_t output_volume_percent_ = 100;
    std::vector<os::AudioDeviceInfo> capture_devices_;
    bool has_capture_endpoint_ = false;
    bool is_mic_muted_ = false;
    int32_t mic_volume_percent_ = 100;
    std::vector<AudioAppSessionInfo> app_sessions_;
    std::wstring expanded_session_key_;
    ExpandedRoutingPicker expanded_routing_picker_ = ExpandedRoutingPicker::None;

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<ButtonControl> refresh_btn_;
    std::shared_ptr<ContentViewport> scroll_viewport_;
    std::shared_ptr<SliderControl> output_volume_slider_;
    std::shared_ptr<SliderControl> mic_volume_slider_;
    std::shared_ptr<ButtonControl> reset_apps_btn_;
    std::unordered_map<std::wstring, std::shared_ptr<SliderControl>> session_sliders_;

    float smoothed_output_peak_ = 0.0f;
    float smoothed_capture_peak_ = 0.0f;
    std::unordered_map<std::wstring, float> smoothed_session_peaks_;

    std::optional<ViewportHit> hovered_hit_;
    std::optional<ViewportHit> pressed_hit_;
    std::optional<ViewportHit> kb_focus_hit_;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;
    float scroll_offset_y_ = 0.0f;
    float last_reported_desired_height_dip_ = 0.0f;
    bool suppress_height_change_notify_ = false;
    ui::SliderVisualStyle slider_style_ = ui::SliderVisualStyle::Capsule;

    BackRequestedCallback on_back_requested_;
    DeviceSelectedCallback on_device_selected_;
    ContentHeightChangedCallback on_content_height_changed_;
};

} // namespace liteshell::modules
