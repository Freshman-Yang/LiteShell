#pragma once

#include "os/pch.h"
#include "os/system/PowerAndSession.h"
#include "ui/AnimationScheduler.h"
#include "ui/Widget.h"

namespace liteshell::ui {

// ============================================================================
// SmoothScrollController: Impulse-Seeded Analytical Critically Damped Spring
// - Zero-lag Frame-0 onset: advances immediately inside WM_MOUSEWHEEL so pixels
//   move on the very first VBlank (no waiting for a background timer wakeup)
// - Crisp, front-loaded ~115-130ms settle across 60Hz-240Hz+ displays
// - C1 velocity-continuous retargeting across rapid discrete mouse wheel ticks
// - Mathematically guaranteed zero overshoot (velocity bounded <= 0.95*w*|d|)
// - Stream-aware input classifier:
//   * Non-120-multiple deltas (Precision Touchpad / Hi-Res free-spin wheels) ->
//     1:1 direct immediate scroll with 250ms sticky window (no double-inertia)
//   * High-frequency mechanical free-spin +-120 streams -> tightened spring
//   * Power/Energy Saver, Remote Desktop, or disabled OS animations -> 1:1 direct
// ============================================================================

enum class WheelMotionMode : uint8_t {
    DirectImmediate = 0, // PTP / Hi-Res wheel / Power Saver / RDP / Reduced Motion
    DiscreteSmooth,      // Standard discrete +-120 mouse wheel notch
    FastFreeSpinSmooth,  // High-frequency mechanical free-spin +-120 stream
};

class SmoothScrollController {
public:
    using ApplyOffsetCallback = std::function<void(float new_offset_dip)>;
    using SettledCallback = std::function<void()>;

    inline static constexpr float kSpringOmegaRadPerSec = 40.0f;
    inline static constexpr float kFastFreeSpinOmegaRadPerSec = 58.0f;
    inline static constexpr float kWheelImpulseKickRatio = 0.28f;
    inline static constexpr float kSettlePosEpsDip = 0.75f;
    inline static constexpr float kSettleVelEpsDipPerSec = 38.0f;
    inline static constexpr uint64_t kHiResStreamStickyWindowMs = 250u;
    inline static constexpr uint64_t kFastFreeSpinIntervalMs = 24u;
    inline static constexpr uint32_t kFastFreeSpinMinStreak = 3u;

    // Refresh-rate-agnostic slow-tail pacing thresholds (with Schmitt hysteresis).
    // Active scrolling ALWAYS runs at full native display refresh rate (divisor = 1)
    // with exact 1-physical-pixel deduplication; only the imperceptible near-stop tail
    // gently steps down on high-refresh displays and coalesces sub-DIP HiDPI steps.
    inline static constexpr float kTail1EnterVelDipPerSec = 160.0f;
    inline static constexpr float kTail1ExitVelDipPerSec = 220.0f;
    inline static constexpr float kTail1EnterRemDip = 4.5f;
    inline static constexpr float kTail1ExitRemDip = 6.5f;
    inline static constexpr float kTail2EnterVelDipPerSec = 75.0f;
    inline static constexpr float kTail2ExitVelDipPerSec = 110.0f;
    inline static constexpr float kTail2EnterRemDip = 2.0f;
    inline static constexpr float kTail2ExitRemDip = 3.5f;
    inline static constexpr float kTail1TargetIntervalMs = 16.667f; // ~60Hz+ gentle deceleration tail on high-Hz displays
    inline static constexpr float kTail2TargetIntervalMs = 25.0f;   // ~40Hz+ final <2 DIP creep on high-Hz displays

    SmoothScrollController() = default;
    ~SmoothScrollController() = default;

    SmoothScrollController(const SmoothScrollController&) = delete;
    SmoothScrollController& operator=(const SmoothScrollController&) = delete;

    void SetOnSettledCallback(SettledCallback cb) {
        on_settled_cb_ = std::move(cb);
    }

    // Queries Windows SPI_GETWHEELSCROLLLINES (cached for 2s).
    // Returns 0xFFFFFFFF (WHEEL_PAGESCROLL) when user enabled page-at-a-time wheel scroll.
    [[nodiscard]] static uint32_t QuerySystemWheelScrollLines() noexcept {
        static std::atomic<uint64_t> s_last_query_ms{0};
        static std::atomic<uint32_t> s_cached_lines{3u};
        const uint64_t now = ::GetTickCount64();
        const uint64_t prev = s_last_query_ms.load(std::memory_order_relaxed);
        if (prev == 0 || (now - prev) >= 2000u) {
            UINT lines = 3u;
            if (::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0) != FALSE) {
                if (lines == 0u) {
                    lines = 3u;
                }
                s_cached_lines.store(lines, std::memory_order_relaxed);
            }
            s_last_query_ms.store(now, std::memory_order_relaxed);
        }
        return s_cached_lines.load(std::memory_order_relaxed);
    }

    // Unified reduced-motion check (Energy/Power Saver, RDP, SPI_GETCLIENTAREAANIMATION).
    [[nodiscard]] static bool AreSystemAnimationsEnabled() noexcept {
        return AnimationScheduler::AreUiAnimationsEnabled();
    }

    // Resolves exact raw Win32 WHEEL_DELTA units (120 = 1 discrete notch).
    [[nodiscard]] static int32_t ResolveRawWheelDelta(
        float wheel_delta,
        int16_t raw_wheel_delta = 0) noexcept {
        if (raw_wheel_delta != 0) {
            return static_cast<int32_t>(raw_wheel_delta);
        }
        return static_cast<int32_t>(std::lround(wheel_delta * static_cast<float>(WHEEL_DELTA)));
    }

    // Classifies an incoming WM_MOUSEWHEEL / WM_MOUSEHWHEEL stream:
    // - Non-120-multiple deltas (PTP at any speed, Logitech MagSpeed/Hi-Res wheels) bypass
    //   immediately and arm a 250ms sticky window so incidental +-120 frames mid-gesture do not
    //   trigger spring interpolation or double-inertia.
    // - Sustained high-frequency +-120 bursts (legacy optical free-spin wheels) tighten spring
    //   stiffness so the viewport stays locked tightly to rapid wheel flicks.
    [[nodiscard]] WheelMotionMode ClassifyWheelInput(
        float wheel_delta,
        int16_t raw_wheel_delta = 0,
        uint64_t now_ms = ::GetTickCount64()) noexcept {
        if (!AreSystemAnimationsEnabled()) {
            discrete_fast_streak_ = 0;
            return WheelMotionMode::DirectImmediate;
        }

        const int32_t raw_delta = ResolveRawWheelDelta(wheel_delta, raw_wheel_delta);
        if (raw_delta == 0) {
            return WheelMotionMode::DirectImmediate;
        }

        const int32_t abs_raw = std::abs(raw_delta);
        const bool is_exact_notch_multiple =
            (abs_raw >= WHEEL_DELTA) && ((abs_raw % WHEEL_DELTA) == 0);

        if (!is_exact_notch_multiple) {
            last_hires_input_ms_ = now_ms;
            discrete_fast_streak_ = 0;
            return WheelMotionMode::DirectImmediate;
        }

        if (last_hires_input_ms_ != 0u &&
            now_ms >= last_hires_input_ms_ &&
            (now_ms - last_hires_input_ms_) <= kHiResStreamStickyWindowMs) {
            last_hires_input_ms_ = now_ms;
            discrete_fast_streak_ = 0;
            return WheelMotionMode::DirectImmediate;
        }

        const int8_t sign = (raw_delta > 0) ? 1 : -1;
        if (last_discrete_input_ms_ != 0u &&
            now_ms >= last_discrete_input_ms_ &&
            (now_ms - last_discrete_input_ms_) <= kFastFreeSpinIntervalMs &&
            sign == last_discrete_sign_) {
            discrete_fast_streak_ = (std::min)(discrete_fast_streak_ + 1u, 16u);
        } else {
            discrete_fast_streak_ = 1u;
        }
        last_discrete_input_ms_ = now_ms;
        last_discrete_sign_ = sign;

        if (discrete_fast_streak_ >= kFastFreeSpinMinStreak) {
            return WheelMotionMode::FastFreeSpinSmooth;
        }
        return WheelMotionMode::DiscreteSmooth;
    }

    // Stateless helper retained for simple callers.
    [[nodiscard]] static bool ShouldAnimateWheelDelta(
        float wheel_delta,
        int16_t raw_wheel_delta = 0) noexcept {
        if (!AreSystemAnimationsEnabled()) {
            return false;
        }
        const int32_t abs_raw = std::abs(ResolveRawWheelDelta(wheel_delta, raw_wheel_delta));
        return (abs_raw >= WHEEL_DELTA) && ((abs_raw % WHEEL_DELTA) == 0);
    }

    // Computes scroll step (DIP) for 1 full wheel notch given line/row step and viewport height.
    [[nodiscard]] static float ComputeWheelNotchDistanceDip(
        float line_step_dip,
        float viewport_extent_dip) noexcept {
        const uint32_t sys_lines = QuerySystemWheelScrollLines();
        if (sys_lines == WHEEL_PAGESCROLL) {
            return (std::max)(line_step_dip, viewport_extent_dip * 0.9f);
        }
        const float clamped_lines = static_cast<float>(std::clamp(sys_lines, 1u, 12u));
        return line_step_dip * clamped_lines;
    }

    [[nodiscard]] bool IsAnimating() const noexcept {
        return !direct_coalescing_active_ &&
               (anim_handle_ != kInvalidAnimationHandle || in_initial_step_);
    }

    [[nodiscard]] float GetVelocityDipPerSec() const noexcept {
        return IsAnimating() ? velocity_dip_per_sec_ : 0.0f;
    }

    // True only during genuinely high-velocity / long-distance glides so transient
    // off-screen-bound rows don't flood the MTA decode pool, while short scrolls and
    // deceleration tails decode visible icons immediately instead of waiting for settle.
    [[nodiscard]] bool IsFastScrolling() const noexcept {
        return IsAnimating() &&
               (std::abs(target_dip_ - position_dip_) > 220.0f ||
                std::abs(velocity_dip_per_sec_) > 1800.0f);
    }

    [[nodiscard]] float GetTargetOffset() const noexcept {
        return target_dip_;
    }

    // Immediately stops any active scroll animation and syncs internal state to synced_offset_dip.
    // Must be called when user drags scrollbar, clicks track, changes directory/mode, or scrolls directly.
    void Cancel(WidgetHost* host, float synced_offset_dip) noexcept {
        if (anim_handle_ != kInvalidAnimationHandle) {
            if (host != nullptr) {
                host->GetAnimations().Cancel(anim_handle_, false);
            }
            anim_handle_ = kInvalidAnimationHandle;
        }
        in_initial_step_ = false;
        position_dip_ = synced_offset_dip;
        target_dip_ = synced_offset_dip;
        velocity_dip_per_sec_ = 0.0f;
        active_omega_rad_per_sec_ = kSpringOmegaRadPerSec;
        ms_since_last_present_ = 0.0f;
        last_applied_dip_ = synced_offset_dip;
        last_applied_phys_px_ = 0;
        has_applied_phys_px_ = false;
        cadence_tier_ = 0u;
        force_next_present_ = false;
        direct_coalescing_active_ = false;
        direct_idle_ticks_ = 0u;
    }

    // Updates scroll bounds (e.g. after resize or item count change) while keeping any active
    // animation clamped safely within [0, max_scroll_dip].
    void UpdateBounds(WidgetHost* host, float current_offset_dip, float max_scroll_dip) noexcept {
        max_dip_ = (std::max)(0.0f, max_scroll_dip);
        if (max_dip_ <= 0.05f) {
            Cancel(host, 0.0f);
            return;
        }
        const float clamped_cur = std::clamp(current_offset_dip, 0.0f, max_dip_);
        if (IsAnimating() || direct_coalescing_active_) {
            position_dip_ = clamped_cur;
            target_dip_ = std::clamp(target_dip_, 0.0f, max_dip_);
            if (direct_coalescing_active_ && std::abs(clamped_cur - last_applied_dip_) > 1e-4f) {
                last_applied_dip_ = clamped_cur;
                if (host != nullptr) {
                    const float scale_factor = (std::max)(0.5f, host->GetScaleFactor());
                    last_applied_phys_px_ = static_cast<int64_t>(
                        std::llround(static_cast<double>(clamped_cur) * static_cast<double>(scale_factor)));
                    has_applied_phys_px_ = true;
                } else {
                    has_applied_phys_px_ = false;
                }
            }
        } else {
            position_dip_ = clamped_cur;
            target_dip_ = position_dip_;
            velocity_dip_per_sec_ = 0.0f;
        }
    }

    // Handles a mouse wheel event by converting wheel_delta (in notch units) into DIP offset.
    // Returns true if the target offset changed or an animation was armed/applied.
    bool HandleWheel(
        Widget* owner,
        float current_offset_dip,
        float max_scroll_dip,
        float wheel_delta,
        float notch_distance_dip,
        ApplyOffsetCallback apply_offset,
        int16_t raw_wheel_delta = 0) {
        if (std::abs(wheel_delta) <= 1e-4f || notch_distance_dip <= 0.0f) {
            return false;
        }
        const WheelMotionMode mode = ClassifyWheelInput(wheel_delta, raw_wheel_delta);
        const bool animate = (mode != WheelMotionMode::DirectImmediate);
        active_omega_rad_per_sec_ =
            (mode == WheelMotionMode::FastFreeSpinSmooth)
                ? kFastFreeSpinOmegaRadPerSec
                : kSpringOmegaRadPerSec;
        const float delta_dip = -wheel_delta * notch_distance_dip;
        return ScrollByDelta(
            owner,
            current_offset_dip,
            max_scroll_dip,
            delta_dip,
            animate,
            std::move(apply_offset));
    }

    // Scrolls by delta_dip relative to the current target (if animating) or current_offset_dip.
    bool ScrollByDelta(
        Widget* owner,
        float current_offset_dip,
        float max_scroll_dip,
        float delta_dip,
        bool animate,
        ApplyOffsetCallback apply_offset) {
        max_dip_ = (std::max)(0.0f, max_scroll_dip);
        WidgetHost* host = (owner != nullptr) ? owner->GetHost() : nullptr;

        if (!animate || owner == nullptr || host == nullptr) {
            // Direct 1:1 mode (PTP / Hi-Res / Power Saver / Reduced Motion):
            // zero-lag Frame-0 onset + VSync-coalesced 1:1 flush so 125Hz-1000Hz input streams
            // never submit overwritten mid-VBlank duplicate Presents.
            return ApplyDirectCoalescedDelta(
                owner,
                host,
                current_offset_dip,
                delta_dip,
                std::move(apply_offset));
        }

        if (direct_coalescing_active_) {
            Cancel(host, std::clamp(current_offset_dip, 0.0f, max_dip_));
        }

        const bool was_running =
            (anim_handle_ != kInvalidAnimationHandle) &&
            host->GetAnimations().IsRunning(anim_handle_);
        if (!was_running) {
            anim_handle_ = kInvalidAnimationHandle;
            position_dip_ = std::clamp(current_offset_dip, 0.0f, max_dip_);
            target_dip_ = position_dip_;
            velocity_dip_per_sec_ = 0.0f;
        }

        const float next_target = std::clamp(target_dip_ + delta_dip, 0.0f, max_dip_);
        return DriveToTarget(
            owner,
            host,
            was_running,
            current_offset_dip,
            next_target,
            delta_dip,
            true,
            std::move(apply_offset));
    }

    // Scrolls directly or smoothly to an absolute target offset in DIP.
    bool ScrollTo(
        Widget* owner,
        float current_offset_dip,
        float max_scroll_dip,
        float new_target_dip,
        bool animate,
        ApplyOffsetCallback apply_offset) {
        max_dip_ = (std::max)(0.0f, max_scroll_dip);
        WidgetHost* host = (owner != nullptr) ? owner->GetHost() : nullptr;
        if (direct_coalescing_active_) {
            Cancel(host, std::clamp(current_offset_dip, 0.0f, max_dip_));
        }
        const bool was_running =
            (anim_handle_ != kInvalidAnimationHandle) &&
            (host != nullptr) &&
            host->GetAnimations().IsRunning(anim_handle_);
        if (!was_running) {
            anim_handle_ = kInvalidAnimationHandle;
            position_dip_ = std::clamp(current_offset_dip, 0.0f, max_dip_);
            target_dip_ = position_dip_;
            velocity_dip_per_sec_ = 0.0f;
        }

        const float clamped_target = std::clamp(new_target_dip, 0.0f, max_dip_);
        const float delta_dip = clamped_target - target_dip_;
        return DriveToTarget(
            owner,
            host,
            was_running,
            current_offset_dip,
            clamped_target,
            delta_dip,
            animate && AreSystemAnimationsEnabled(),
            std::move(apply_offset));
    }

private:
    bool ApplyDirectCoalescedDelta(
        Widget* owner,
        WidgetHost* host,
        float current_offset_dip,
        float delta_dip,
        ApplyOffsetCallback apply_offset) {
        if (!apply_offset) {
            return false;
        }

        const bool can_vsync_coalesce =
            (owner != nullptr) &&
            (host != nullptr) &&
            (host->GetHwnd() != nullptr) &&
            (::IsWindowVisible(host->GetHwnd()) != FALSE) &&
            (::IsIconic(host->GetHwnd()) == FALSE);
        if (!can_vsync_coalesce) {
            const float direct_target = std::clamp(current_offset_dip + delta_dip, 0.0f, max_dip_);
            Cancel(host, direct_target);
            if (std::abs(direct_target - current_offset_dip) > 0.05f) {
                apply_offset(direct_target);
                return true;
            }
            return false;
        }

        const bool was_direct_running =
            direct_coalescing_active_ &&
            (anim_handle_ != kInvalidAnimationHandle) &&
            host->GetAnimations().IsRunning(anim_handle_);

        if (!was_direct_running) {
            // Cancel any prior spring animation so taking over mid-spring anchors cleanly
            // to the current visible offset with zero jump.
            Cancel(host, std::clamp(current_offset_dip, 0.0f, max_dip_));
            const float direct_target = std::clamp(current_offset_dip + delta_dip, 0.0f, max_dip_);
            if (std::abs(direct_target - current_offset_dip) <= 0.05f) {
                return false;
            }

            const float scale_factor = (std::max)(0.5f, host->GetScaleFactor());
            position_dip_ = direct_target;
            target_dip_ = direct_target;
            last_applied_dip_ = direct_target;
            last_applied_phys_px_ = static_cast<int64_t>(
                std::llround(static_cast<double>(direct_target) * static_cast<double>(scale_factor)));
            has_applied_phys_px_ = true;
            direct_coalescing_active_ = true;
            direct_idle_ticks_ = 0u;
            apply_cb_ = std::move(apply_offset);

            in_initial_step_ = true;
            {
                auto cb = apply_cb_;
                cb(direct_target);
            }
            const bool still_active = in_initial_step_ && direct_coalescing_active_;
            in_initial_step_ = false;
            if (!still_active) {
                return true;
            }

            std::weak_ptr<Widget> weak_owner = owner->weak_from_this();
            const uint64_t owner_tag = reinterpret_cast<uint64_t>(owner);
            anim_handle_ = host->GetAnimations().StartPacedTick(
                [this, weak_owner](float) -> AnimationScheduler::TickResult {
                    auto locked = weak_owner.lock();
                    if (!locked) {
                        return AnimationScheduler::TickResult::StopNoRender;
                    }
                    WidgetHost* live_host = locked->GetHost();
                    const float live_scale =
                        (live_host != nullptr) ? live_host->GetScaleFactor() : 1.0f;
                    return StepDirectCoalesce(live_scale);
                },
                [this, weak_owner](bool) {
                    if (auto locked = weak_owner.lock()) {
                        anim_handle_ = kInvalidAnimationHandle;
                        direct_coalescing_active_ = false;
                        direct_idle_ticks_ = 0u;
                    }
                },
                owner_tag);
            return true;
        }

        target_dip_ = std::clamp(target_dip_ + delta_dip, 0.0f, max_dip_);
        apply_cb_ = std::move(apply_offset);
        direct_idle_ticks_ = 0u;
        return std::abs(target_dip_ - last_applied_dip_) > 0.05f;
    }

    AnimationScheduler::TickResult StepDirectCoalesce(float scale_factor) {
        if (!direct_coalescing_active_) {
            anim_handle_ = kInvalidAnimationHandle;
            direct_idle_ticks_ = 0u;
            return AnimationScheduler::TickResult::StopNoRender;
        }

        const float safe_scale = (std::max)(0.5f, scale_factor);
        const float clamped_target = std::clamp(target_dip_, 0.0f, max_dip_);
        target_dip_ = clamped_target;
        const bool has_pending = std::abs(clamped_target - last_applied_dip_) > 0.05f;
        if (has_pending) {
            const int64_t next_phys_px = static_cast<int64_t>(
                std::llround(static_cast<double>(clamped_target) * static_cast<double>(safe_scale)));
            const bool crossed_phys_px =
                !has_applied_phys_px_ || (next_phys_px != last_applied_phys_px_);
            if (crossed_phys_px) {
                position_dip_ = clamped_target;
                last_applied_phys_px_ = next_phys_px;
                last_applied_dip_ = clamped_target;
                has_applied_phys_px_ = true;
                direct_idle_ticks_ = 0u;
                if (apply_cb_) {
                    auto cb = apply_cb_;
                    cb(clamped_target);
                }
                if (!direct_coalescing_active_) {
                    return AnimationScheduler::TickResult::StopNoRender;
                }
                return AnimationScheduler::TickResult::ContinueAndRender;
            }
        }

        if (++direct_idle_ticks_ >= 3u) {
            direct_coalescing_active_ = false;
            direct_idle_ticks_ = 0u;
            anim_handle_ = kInvalidAnimationHandle;
            if (has_pending) {
                position_dip_ = clamped_target;
                last_applied_dip_ = clamped_target;
                last_applied_phys_px_ = static_cast<int64_t>(
                    std::llround(static_cast<double>(clamped_target) * static_cast<double>(safe_scale)));
                has_applied_phys_px_ = true;
                if (apply_cb_) {
                    auto cb = apply_cb_;
                    cb(clamped_target);
                }
            }
            if (on_settled_cb_) {
                auto settled_cb = on_settled_cb_;
                settled_cb();
            }
            return has_pending
                ? AnimationScheduler::TickResult::StopAndRender
                : AnimationScheduler::TickResult::StopNoRender;
        }

        return AnimationScheduler::TickResult::ContinueSkipRender;
    }

    bool DriveToTarget(
        Widget* owner,
        WidgetHost* host,
        bool was_running,
        float current_offset_dip,
        float next_target,
        float impulse_delta_dip,
        bool animate,
        ApplyOffsetCallback apply_offset) {
        if (!apply_offset) {
            return false;
        }

        if (!was_running && std::abs(next_target - current_offset_dip) <= 0.05f) {
            return false;
        }

        if (!animate || owner == nullptr || host == nullptr) {
            Cancel(host, next_target);
            if (std::abs(next_target - current_offset_dip) > 0.05f) {
                apply_offset(next_target);
                return true;
            }
            return false;
        }

        const float target_change = next_target - target_dip_;
        target_dip_ = next_target;
        const float remaining = target_dip_ - position_dip_;

        if (std::abs(remaining) <= kSettlePosEpsDip &&
            std::abs(velocity_dip_per_sec_) <= kSettleVelEpsDipPerSec) {
            Cancel(host, target_dip_);
            if (std::abs(target_dip_ - current_offset_dip) > 0.05f) {
                apply_offset(target_dip_);
                return true;
            }
            return false;
        }

        if (std::abs(target_change) > 0.01f) {
            // Crisp direction reversal: damp opposing momentum immediately.
            const bool reversed = (velocity_dip_per_sec_ * remaining < 0.0f);
            if (reversed) {
                velocity_dip_per_sec_ *= 0.2f;
            }

            // Add initial velocity kick for instant tactile response,
            // strictly bounded <= 0.95 * omega * |remaining| to guarantee zero overshoot.
            const float omega = active_omega_rad_per_sec_;
            const float kick_delta =
                (std::abs(impulse_delta_dip) > 0.01f) ? target_change : 0.0f;
            velocity_dip_per_sec_ += kWheelImpulseKickRatio * omega * kick_delta;

            const float max_safe_vel = 0.95f * omega * std::abs(remaining);
            if (remaining > 0.0f) {
                velocity_dip_per_sec_ = (std::min)(velocity_dip_per_sec_, max_safe_vel);
            } else if (remaining < 0.0f) {
                velocity_dip_per_sec_ = (std::max)(velocity_dip_per_sec_, -max_safe_vel);
            }

            // Wake immediately out of slow tail or on direction reversal so native-Hz feel never lags.
            if (was_running && (reversed || cadence_tier_ >= 1u)) {
                cadence_tier_ = 0u;
                force_next_present_ = true;
            }
        }

        apply_cb_ = std::move(apply_offset);

        if (!was_running) {
            const float scale_factor = (std::max)(0.5f, host->GetScaleFactor());
            last_applied_dip_ = position_dip_;
            last_applied_phys_px_ = static_cast<int64_t>(
                std::llround(static_cast<double>(position_dip_) * static_cast<double>(scale_factor)));
            has_applied_phys_px_ = true;
            ms_since_last_present_ = 0.0f;
            cadence_tier_ = 0u;
            force_next_present_ = true;

            // Mark spring active during synchronous Frame-0 step so re-entrant layout/UpdateBounds
            // calls inside apply_cb_ preserve target_dip_ and velocity_dip_per_sec_.
            in_initial_step_ = true;
            // Immediate Frame-0 step matching exactly one display period so the viewport
            // begins moving on the very first frame with zero Frame-0 -> Frame-1 velocity cliff.
            const float first_step_ms =
                std::clamp(host->GetEstimatedFrameIntervalMs(), 2.0f, 16.667f);
            const AnimationScheduler::TickResult first_res =
                StepSpring(first_step_ms, scale_factor, first_step_ms);
            const bool keep_running =
                (first_res == AnimationScheduler::TickResult::ContinueAndRender ||
                 first_res == AnimationScheduler::TickResult::ContinueSkipRender);
            const bool still_active = in_initial_step_;
            in_initial_step_ = false;
            if (!keep_running || !still_active) {
                return true;
            }

            std::weak_ptr<Widget> weak_owner = owner->weak_from_this();
            const uint64_t owner_tag = reinterpret_cast<uint64_t>(owner);
            anim_handle_ = host->GetAnimations().StartPacedTick(
                [this, weak_owner](float delta_ms) -> AnimationScheduler::TickResult {
                    auto locked = weak_owner.lock();
                    if (!locked) {
                        return AnimationScheduler::TickResult::StopNoRender;
                    }
                    WidgetHost* live_host = locked->GetHost();
                    const float live_scale =
                        (live_host != nullptr) ? live_host->GetScaleFactor() : 1.0f;
                    const float live_period =
                        (live_host != nullptr) ? live_host->GetEstimatedFrameIntervalMs() : 16.667f;
                    return StepSpring(delta_ms, live_scale, live_period);
                },
                [this, weak_owner](bool) {
                    if (auto locked = weak_owner.lock()) {
                        anim_handle_ = kInvalidAnimationHandle;
                    }
                },
                owner_tag);
        }

        return true;
    }

    void UpdateCadenceTier(float abs_vel, float abs_rem) noexcept {
        if (cadence_tier_ == 2u) {
            if (abs_vel > kTail2ExitVelDipPerSec || abs_rem > kTail2ExitRemDip) {
                cadence_tier_ = 1u;
            } else {
                return;
            }
        } else if (abs_vel < kTail2EnterVelDipPerSec && abs_rem < kTail2EnterRemDip) {
            cadence_tier_ = 2u;
            return;
        }

        if (cadence_tier_ == 1u) {
            if (abs_vel > kTail1ExitVelDipPerSec || abs_rem > kTail1ExitRemDip) {
                cadence_tier_ = 0u;
            }
        } else if (abs_vel < kTail1EnterVelDipPerSec && abs_rem < kTail1EnterRemDip) {
            cadence_tier_ = 1u;
        }
    }

    AnimationScheduler::TickResult StepSpring(
        float delta_ms,
        float scale_factor,
        float frame_period_ms) {
        if (!AreSystemAnimationsEnabled()) {
            position_dip_ = target_dip_;
            velocity_dip_per_sec_ = 0.0f;
            active_omega_rad_per_sec_ = kSpringOmegaRadPerSec;
            anim_handle_ = kInvalidAnimationHandle;
            in_initial_step_ = false;
            const bool need_apply =
                !has_applied_phys_px_ || std::abs(position_dip_ - last_applied_dip_) > 0.01f;
            if (need_apply && apply_cb_) {
                last_applied_dip_ = position_dip_;
                auto cb = apply_cb_;
                cb(position_dip_);
            }
            if (on_settled_cb_) {
                auto settled_cb = on_settled_cb_;
                settled_cb();
            }
            return need_apply
                       ? AnimationScheduler::TickResult::StopAndRender
                       : AnimationScheduler::TickResult::StopNoRender;
        }

        const float clamped_delta_ms = std::clamp(delta_ms, 0.5f, 50.0f);
        const float dt = clamped_delta_ms * 0.001f;
        const float omega = active_omega_rad_per_sec_;
        const float d0 = position_dip_ - target_dip_;
        const float v0 = velocity_dip_per_sec_;
        const float exp_term = std::exp(-omega * dt);
        const float c2 = v0 + omega * d0;

        position_dip_ = target_dip_ + exp_term * (d0 + c2 * dt);
        velocity_dip_per_sec_ = exp_term * (v0 - omega * c2 * dt);

        if (position_dip_ <= 0.0f) {
            position_dip_ = 0.0f;
            if (velocity_dip_per_sec_ < 0.0f) {
                velocity_dip_per_sec_ = 0.0f;
            }
        } else if (position_dip_ >= max_dip_) {
            position_dip_ = max_dip_;
            if (velocity_dip_per_sec_ > 0.0f) {
                velocity_dip_per_sec_ = 0.0f;
            }
        }

        const float abs_rem = std::abs(target_dip_ - position_dip_);
        const float abs_vel = std::abs(velocity_dip_per_sec_);
        const bool settled =
            (abs_rem <= kSettlePosEpsDip) &&
            (abs_vel <= kSettleVelEpsDipPerSec);

        const float safe_scale = (std::max)(0.5f, scale_factor);

        if (settled) {
            position_dip_ = target_dip_;
            velocity_dip_per_sec_ = 0.0f;
            active_omega_rad_per_sec_ = kSpringOmegaRadPerSec;
            anim_handle_ = kInvalidAnimationHandle;
            in_initial_step_ = false;
            ms_since_last_present_ = 0.0f;
            cadence_tier_ = 0u;
            force_next_present_ = false;

            const int64_t final_phys_px = static_cast<int64_t>(
                std::llround(static_cast<double>(position_dip_) * static_cast<double>(safe_scale)));
            const bool need_apply =
                !has_applied_phys_px_ ||
                (final_phys_px != last_applied_phys_px_) ||
                (std::abs(position_dip_ - last_applied_dip_) > 0.05f);

            if (need_apply && apply_cb_) {
                last_applied_phys_px_ = final_phys_px;
                last_applied_dip_ = position_dip_;
                has_applied_phys_px_ = true;
                auto cb = apply_cb_;
                cb(position_dip_);
            }

            if (on_settled_cb_) {
                auto settled_cb = on_settled_cb_;
                settled_cb();
            }

            return need_apply
                       ? AnimationScheduler::TickResult::StopAndRender
                       : AnimationScheduler::TickResult::StopNoRender;
        }

        // Accumulate wall time since last presented frame and update slow-tail cadence tier.
        ms_since_last_present_ += clamped_delta_ms;
        UpdateCadenceTier(abs_vel, abs_rem);

        if (!force_next_present_ && cadence_tier_ >= 1u) {
            const float safe_period_ms = std::clamp(frame_period_ms, 2.0f, 20.0f);
            // Only engage tail VBlank skipping on high-refresh displays (> ~83Hz);
            // standard 60Hz displays keep divisor = 1 and rely on exact physical-pixel gating.
            if (safe_period_ms < 12.0f) {
                const float desired_interval_ms =
                    (cadence_tier_ == 1u) ? kTail1TargetIntervalMs : kTail2TargetIntervalMs;
                const int32_t divisor = (std::max)(
                    1, static_cast<int32_t>(std::lround(desired_interval_ms / safe_period_ms)));
                if (divisor > 1) {
                    const float cadence_gate_ms = (static_cast<float>(divisor) - 0.42f) * safe_period_ms;
                    if (ms_since_last_present_ < cadence_gate_ms) {
                        return AnimationScheduler::TickResult::ContinueSkipRender;
                    }
                }
            }
        }

        // Physical-pixel change gate: skip Present when quantized physical offset did not move
        // by at least min_delta_px (1 physical px in active motion; ~1 DIP on HiDPI slow tail).
        const int64_t next_phys_px = static_cast<int64_t>(
            std::llround(static_cast<double>(position_dip_) * static_cast<double>(safe_scale)));
        const int64_t min_delta_px =
            (cadence_tier_ >= 1u && safe_scale >= 1.5f)
                ? (std::max)(2LL, static_cast<int64_t>(std::lround(static_cast<double>(safe_scale))))
                : 1LL;
        const int64_t delta_phys_px =
            has_applied_phys_px_ ? std::llabs(next_phys_px - last_applied_phys_px_) : min_delta_px;

        if (delta_phys_px < min_delta_px) {
            return AnimationScheduler::TickResult::ContinueSkipRender;
        }

        const float snapped_dip = std::clamp(
            static_cast<float>(static_cast<double>(next_phys_px) / static_cast<double>(safe_scale)),
            0.0f,
            max_dip_);
        last_applied_phys_px_ = next_phys_px;
        last_applied_dip_ = snapped_dip;
        has_applied_phys_px_ = true;
        ms_since_last_present_ = 0.0f;
        force_next_present_ = false;

        if (apply_cb_) {
            auto cb = apply_cb_;
            cb(snapped_dip);
        }

        const bool still_running = (anim_handle_ != kInvalidAnimationHandle || in_initial_step_);
        return still_running
                   ? AnimationScheduler::TickResult::ContinueAndRender
                   : AnimationScheduler::TickResult::StopAndRender;
    }

    float position_dip_ = 0.0f;
    float target_dip_ = 0.0f;
    float velocity_dip_per_sec_ = 0.0f;
    float max_dip_ = 0.0f;
    float active_omega_rad_per_sec_ = kSpringOmegaRadPerSec;
    float ms_since_last_present_ = 0.0f;
    float last_applied_dip_ = 0.0f;
    int64_t last_applied_phys_px_ = 0;
    bool has_applied_phys_px_ = false;
    uint8_t cadence_tier_ = 0u;
    bool force_next_present_ = false;
    uint64_t last_hires_input_ms_ = 0u;
    uint64_t last_discrete_input_ms_ = 0u;
    uint32_t discrete_fast_streak_ = 0u;
    int8_t last_discrete_sign_ = 0;
    bool in_initial_step_ = false;
    bool direct_coalescing_active_ = false;
    uint8_t direct_idle_ticks_ = 0u;
    AnimationHandle anim_handle_ = kInvalidAnimationHandle;
    ApplyOffsetCallback apply_cb_;
    SettledCallback on_settled_cb_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::SmoothScrollController;
using ui::WheelMotionMode;
} // namespace liteshell
