#pragma once

#include "os/pch.h"

namespace liteshell::ui {

// ============================================================================
// 4.1.3 Easing Curves & Property Interpolation Primitives
// ============================================================================

enum class EasingType : uint8_t {
    Linear = 0,
    EaseInQuad,
    EaseOutQuad,
    EaseInOutQuad,
    EaseInCubic,
    EaseOutCubic,
    EaseInOutCubic,
    EaseOutQuart,
    EaseInOutQuart,
    EaseOutExpo,
    EaseOutBack,
    SpringSmooth,
};

[[nodiscard]] float EvaluateEasing(EasingType easing, float t) noexcept;

[[nodiscard]] constexpr float LerpFloat(float from, float to, float t) noexcept {
    return from + (to - from) * t;
}

[[nodiscard]] constexpr PointF LerpPoint(const PointF& from, const PointF& to, float t) noexcept {
    return PointF{
        LerpFloat(from.x, to.x, t),
        LerpFloat(from.y, to.y, t),
    };
}

[[nodiscard]] constexpr SizeF LerpSize(const SizeF& from, const SizeF& to, float t) noexcept {
    return SizeF{
        LerpFloat(from.width, to.width, t),
        LerpFloat(from.height, to.height, t),
    };
}

[[nodiscard]] constexpr RectF LerpRect(const RectF& from, const RectF& to, float t) noexcept {
    return RectF{
        LerpFloat(from.left, to.left, t),
        LerpFloat(from.top, to.top, t),
        LerpFloat(from.right, to.right, t),
        LerpFloat(from.bottom, to.bottom, t),
    };
}

[[nodiscard]] constexpr ColorRgba LerpColor(const ColorRgba& from, const ColorRgba& to, float t) noexcept {
    return ColorRgba{
        LerpFloat(from.r, to.r, t),
        LerpFloat(from.g, to.g, t),
        LerpFloat(from.b, to.b, t),
        LerpFloat(from.a, to.a, t),
    };
}

using AnimationHandle = uint64_t;
inline constexpr AnimationHandle kInvalidAnimationHandle = 0;

// ============================================================================
// 4.1.3 VSync-Bound Property Interpolation & Transition Scheduler
// ============================================================================

class AnimationScheduler {
public:
    enum class TickResult : uint8_t {
        StopNoRender = 0,       // Finish track; do not force invalidation/Present
        StopAndRender,          // Finish track; visual state changed this frame
        ContinueSkipRender,     // Keep track running; skip invalidation/Present this VBlank
        ContinueAndRender,      // Keep track running; visual state changed this frame
    };

    using FloatUpdateCallback = std::function<void(float value)>;
    using PointUpdateCallback = std::function<void(const PointF& value)>;
    using RectUpdateCallback = std::function<void(const RectF& value)>;
    using ColorUpdateCallback = std::function<void(const ColorRgba& value)>;
    using TickCallback = std::function<bool(float delta_ms)>;
    using PacedTickCallback = std::function<TickResult(float delta_ms)>;
    using CompletionCallback = std::function<void(bool completed_naturally)>;
    using FrameInvalidationCallback = std::function<void()>;
    using ActiveStateChangedCallback = std::function<void(bool has_active_animations)>;

    AnimationScheduler();
    ~AnimationScheduler() = default;

    AnimationScheduler(const AnimationScheduler&) = delete;
    AnimationScheduler& operator=(const AnimationScheduler&) = delete;

    // Unified UI motion policy: returns false when Power/Energy Saver is active,
    // inside a Remote Desktop session, or when Windows client-area animations are disabled.
    [[nodiscard]] static bool AreUiAnimationsEnabled() noexcept;

    // Registers an optional callback invoked whenever a VSync tick updates at least one animation.
    void SetFrameInvalidationCallback(FrameInvalidationCallback callback);

    // Registers an optional callback invoked immediately when active animation state flips (0 <-> >0),
    // allowing the host window to start/stop its VSync frame timer with zero idle wakeups.
    void SetActiveStateChangedCallback(ActiveStateChangedCallback callback);

    // Starts a scalar float transition (opacity, offset, scale, width, etc.).
    AnimationHandle StartFloat(
        float from,
        float to,
        float duration_ms,
        EasingType easing,
        FloatUpdateCallback on_update,
        CompletionCallback on_complete = nullptr,
        float delay_ms = 0.0f,
        uint64_t owner_tag = 0);

    // Starts a quantized/change-gated scalar float transition that skips intermediate
    // invalidation & Present whenever the quantized output bucket did not change.
    // Quantizes relative to `to` so bucket 0 always snaps to exact `to` with zero tail dupes.
    AnimationHandle StartPacedFloat(
        float from,
        float to,
        float duration_ms,
        EasingType easing,
        float min_step,
        FloatUpdateCallback on_update,
        CompletionCallback on_complete = nullptr,
        float delay_ms = 0.0f,
        uint64_t owner_tag = 0);

    // Starts a 2D point transition (position / scroll offset).
    AnimationHandle StartPoint(
        const PointF& from,
        const PointF& to,
        float duration_ms,
        EasingType easing,
        PointUpdateCallback on_update,
        CompletionCallback on_complete = nullptr,
        float delay_ms = 0.0f,
        uint64_t owner_tag = 0);

    // Starts a rectangle bounds transition (panel flyout / pill indicator).
    AnimationHandle StartRect(
        const RectF& from,
        const RectF& to,
        float duration_ms,
        EasingType easing,
        RectUpdateCallback on_update,
        CompletionCallback on_complete = nullptr,
        float delay_ms = 0.0f,
        uint64_t owner_tag = 0);

    // Starts an RGBA color transition (hover highlight / toggle state).
    AnimationHandle StartColor(
        const ColorRgba& from,
        const ColorRgba& to,
        float duration_ms,
        EasingType easing,
        ColorUpdateCallback on_update,
        CompletionCallback on_complete = nullptr,
        float delay_ms = 0.0f,
        uint64_t owner_tag = 0);

    // Starts a continuous per-frame callback (e.g. physics-driven smooth scroll).
    // The callback receives elapsed frame delta_ms and returns true to continue or false to finish.
    AnimationHandle StartTick(
        TickCallback on_tick,
        CompletionCallback on_complete = nullptr,
        uint64_t owner_tag = 0);

    // Starts a per-VBlank callback that may intentionally skip Present on frames without
    // meaningful visual/physical-pixel change (ContinueSkipRender / StopNoRender).
    AnimationHandle StartPacedTick(
        PacedTickCallback on_tick,
        CompletionCallback on_complete = nullptr,
        uint64_t owner_tag = 0);

    // Cancels a specific animation by handle.
    bool Cancel(AnimationHandle handle, bool invoke_completion = false);

    // Cancels all animations associated with a specific widget/owner tag.
    void CancelByOwnerTag(uint64_t owner_tag, bool invoke_completion = false);

    // Cancels all active animations immediately.
    void CancelAll(bool invoke_completion = false);

    // Advances all active animations by an explicit delta (in milliseconds).
    // Returns true if any animation is still active or updated this frame.
    bool Tick(float delta_ms);

    // Advances all active animations using high-resolution monotonic clock delta
    // synchronized with VSync frame presentation.
    bool TickVSync();

    // Resets internal VSync timestamp tracking (e.g., when waking from idle).
    void ResetClock() noexcept;

    [[nodiscard]] bool HasActiveAnimations() const noexcept;

    // Returns true when at least one non-cancelled track is actively animating (not merely waiting
    // in delay_ms), allowing hosts to avoid high-frequency VSync wakeups during silent delays.
    [[nodiscard]] bool HasActiveVisualAnimations() const noexcept;

    [[nodiscard]] size_t GetActiveCount() const noexcept;

    [[nodiscard]] bool IsRunning(AnimationHandle handle) const noexcept;

private:
    struct AnimationTrack {
        AnimationHandle handle{kInvalidAnimationHandle};
        uint64_t owner_tag{0};
        float elapsed_ms{0.0f};
        float delay_ms{0.0f};
        float duration_ms{160.0f};
        EasingType easing{EasingType::EaseOutCubic};
        bool cancelled{false};
        bool started{false};

        std::function<bool(float eased_t, bool is_final)> evaluate_fn;
        TickCallback tick_fn;
        PacedTickCallback paced_tick_fn;
        CompletionCallback on_complete;
    };

    AnimationHandle EnqueueTrack(
        float duration_ms,
        float delay_ms,
        EasingType easing,
        uint64_t owner_tag,
        std::function<bool(float, bool)> evaluate_fn,
        CompletionCallback on_complete);

    void NotifyActiveStateIfChanged();

    AnimationHandle next_handle_{1};
    bool is_ticking_{false};
    uint32_t immediate_complete_depth_{0};
    bool last_notified_active_{false};
    std::chrono::steady_clock::time_point last_tick_time_{};
    bool has_last_tick_time_{false};

    std::vector<AnimationTrack> animations_;
    std::vector<AnimationTrack> pending_additions_;
    FrameInvalidationCallback invalidation_callback_;
    ActiveStateChangedCallback active_state_callback_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::AnimationHandle;
using ui::AnimationScheduler;
using ui::EasingType;
using ui::EvaluateEasing;
using ui::kInvalidAnimationHandle;
using ui::LerpColor;
using ui::LerpFloat;
using ui::LerpPoint;
using ui::LerpRect;
using ui::LerpSize;
} // namespace liteshell
