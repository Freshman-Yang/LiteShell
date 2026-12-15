#include "os/pch.h"
#include "os/system/PowerAndSession.h"
#include "ui/AnimationScheduler.h"

namespace liteshell::ui {

float EvaluateEasing(EasingType easing, float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    switch (easing) {
        case EasingType::Linear:
            return t;

        case EasingType::EaseInQuad:
            return t * t;

        case EasingType::EaseOutQuad: {
            const float inv = 1.0f - t;
            return 1.0f - inv * inv;
        }

        case EasingType::EaseInOutQuad:
            return (t < 0.5f)
                       ? (2.0f * t * t)
                       : (1.0f - std::pow(-2.0f * t + 2.0f, 2.0f) * 0.5f);

        case EasingType::EaseInCubic:
            return t * t * t;

        case EasingType::EaseOutCubic: {
            const float inv = 1.0f - t;
            return 1.0f - inv * inv * inv;
        }

        case EasingType::EaseInOutCubic:
            return (t < 0.5f)
                       ? (4.0f * t * t * t)
                       : (1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f);

        case EasingType::EaseOutQuart: {
            const float inv = 1.0f - t;
            const float inv2 = inv * inv;
            return 1.0f - inv2 * inv2;
        }

        case EasingType::EaseInOutQuart:
            return (t < 0.5f)
                       ? (8.0f * t * t * t * t)
                       : (1.0f - std::pow(-2.0f * t + 2.0f, 4.0f) * 0.5f);

        case EasingType::EaseOutExpo:
            return (t >= 1.0f) ? 1.0f : (1.0f - std::pow(2.0f, -10.0f * t));

        case EasingType::EaseOutBack: {
            constexpr float kC1 = 1.70158f;
            constexpr float kC3 = kC1 + 1.0f;
            const float tm1 = t - 1.0f;
            return 1.0f + kC3 * tm1 * tm1 * tm1 + kC1 * tm1 * tm1;
        }

        case EasingType::SpringSmooth: {
            // Critically damped / slightly underdamped smooth Win11 curve
            const float inv = 1.0f - t;
            return 1.0f - (inv * inv * (1.0f + 2.0f * t));
        }

        default:
            return t;
    }
}

AnimationScheduler::AnimationScheduler() = default;

void AnimationScheduler::SetFrameInvalidationCallback(FrameInvalidationCallback callback) {
    invalidation_callback_ = std::move(callback);
}

void AnimationScheduler::SetActiveStateChangedCallback(ActiveStateChangedCallback callback) {
    active_state_callback_ = std::move(callback);
}

bool AnimationScheduler::HasActiveAnimations() const noexcept {
    for (const auto& track : animations_) {
        if (!track.cancelled) {
            return true;
        }
    }
    for (const auto& track : pending_additions_) {
        if (!track.cancelled) {
            return true;
        }
    }
    return false;
}

bool AnimationScheduler::HasActiveVisualAnimations() const noexcept {
    auto is_visual_active = [](const AnimationTrack& track) noexcept -> bool {
        if (track.cancelled) {
            return false;
        }
        if (track.tick_fn || track.paced_tick_fn) {
            return true;
        }
        return track.elapsed_ms >= track.delay_ms;
    };
    for (const auto& track : animations_) {
        if (is_visual_active(track)) {
            return true;
        }
    }
    for (const auto& track : pending_additions_) {
        if (is_visual_active(track)) {
            return true;
        }
    }
    return false;
}

size_t AnimationScheduler::GetActiveCount() const noexcept {
    size_t count = 0;
    for (const auto& track : animations_) {
        if (!track.cancelled) {
            ++count;
        }
    }
    for (const auto& track : pending_additions_) {
        if (!track.cancelled) {
            ++count;
        }
    }
    return count;
}

void AnimationScheduler::NotifyActiveStateIfChanged() {
    const bool now_active = HasActiveAnimations();
    if (!now_active) {
        has_last_tick_time_ = false;
    }
    if (now_active || now_active != last_notified_active_) {
        last_notified_active_ = now_active;
        if (active_state_callback_) {
            auto cb = active_state_callback_;
            cb(now_active);
        }
    }
}

bool AnimationScheduler::AreUiAnimationsEnabled() noexcept {
    return os::PowerAndSession::AreSystemUiAnimationsEnabled();
}

AnimationHandle AnimationScheduler::EnqueueTrack(
    float duration_ms,
    float delay_ms,
    EasingType easing,
    uint64_t owner_tag,
    std::function<bool(float, bool)> evaluate_fn,
    CompletionCallback on_complete) {
    if (!evaluate_fn) {
        return kInvalidAnimationHandle;
    }

    // Power Saver / Reduced Motion / RDP: collapse pure visual transitions directly to final
    // state with zero animation frames, while preserving explicit delay_ms timer semantics.
    if (!AreUiAnimationsEnabled()) {
        if (delay_ms <= 0.0f) {
            duration_ms = 0.0f;
        } else {
            duration_ms = 0.001f;
        }
    }

    // Immediate completion if duration and delay are non-positive.
    if (duration_ms <= 0.0f && delay_ms <= 0.0f) {
        // Defense-in-depth: prevent unbounded synchronous recursion if a caller's on_complete
        // erroneously re-enqueues a 0ms animation loop (e.g. when Power Saver collapses tracks).
        constexpr uint32_t kMaxImmediateCompleteDepth = 8;
        if (immediate_complete_depth_ >= kMaxImmediateCompleteDepth) {
            return kInvalidAnimationHandle;
        }
        ++immediate_complete_depth_;
        struct DepthGuard {
            uint32_t& depth;
            ~DepthGuard() { --depth; }
        } guard{immediate_complete_depth_};

        const bool updated = evaluate_fn(1.0f, true);
        if (on_complete) {
            on_complete(true);
        }
        if (updated && invalidation_callback_) {
            auto inv = invalidation_callback_;
            inv();
        }
        return kInvalidAnimationHandle;
    }

    const AnimationHandle handle = next_handle_++;
    AnimationTrack track{};
    track.handle = handle;
    track.owner_tag = owner_tag;
    track.elapsed_ms = 0.0f;
    track.delay_ms = (std::max)(0.0f, delay_ms);
    track.duration_ms = (std::max)(0.001f, duration_ms);
    track.easing = easing;
    track.evaluate_fn = std::move(evaluate_fn);
    track.on_complete = std::move(on_complete);

    if (is_ticking_) {
        pending_additions_.push_back(std::move(track));
    } else {
        if (!HasActiveAnimations()) {
            has_last_tick_time_ = false;
        }
        animations_.push_back(std::move(track));
        NotifyActiveStateIfChanged();
    }

    return handle;
}

AnimationHandle AnimationScheduler::StartFloat(
    float from,
    float to,
    float duration_ms,
    EasingType easing,
    FloatUpdateCallback on_update,
    CompletionCallback on_complete,
    float delay_ms,
    uint64_t owner_tag) {
    if (!on_update) {
        return kInvalidAnimationHandle;
    }
    return EnqueueTrack(
        duration_ms,
        delay_ms,
        easing,
        owner_tag,
        [from, to, cb = std::move(on_update)](float eased_t, bool) -> bool {
            cb(LerpFloat(from, to, eased_t));
            return true;
        },
        std::move(on_complete));
}

AnimationHandle AnimationScheduler::StartPacedFloat(
    float from,
    float to,
    float duration_ms,
    EasingType easing,
    float min_step,
    FloatUpdateCallback on_update,
    CompletionCallback on_complete,
    float delay_ms,
    uint64_t owner_tag) {
    if (!on_update) {
        return kInvalidAnimationHandle;
    }
    const float safe_step = (min_step > 0.0f) ? min_step : 0.0f;
    const float lo = (std::min)(from, to);
    const float hi = (std::max)(from, to);
    const bool clamp_range = (easing != EasingType::EaseOutBack);
    const int64_t initial_bucket =
        (safe_step > 0.0f)
            ? static_cast<int64_t>(
                  std::llround(static_cast<double>(from - to) / static_cast<double>(safe_step)))
            : int64_t{0};
    const bool initially_at_final = (std::abs(from - to) <= 1e-5f);
    return EnqueueTrack(
        duration_ms,
        delay_ms,
        easing,
        owner_tag,
        [from,
         to,
         safe_step,
         lo,
         hi,
         clamp_range,
         emitted_exact_final = initially_at_final,
         last_bucket = initial_bucket,
         last_val = from,
         cb = std::move(on_update)](float eased_t, bool is_final) mutable -> bool {
            if (is_final) {
                if (emitted_exact_final) {
                    return false;
                }
                emitted_exact_final = true;
                last_bucket = 0;
                last_val = to;
                cb(to);
                return true;
            }

            const float raw = LerpFloat(from, to, eased_t);
            if (safe_step > 0.0f) {
                const int64_t bucket = static_cast<int64_t>(
                    std::llround(static_cast<double>(raw - to) / static_cast<double>(safe_step)));
                if (bucket == last_bucket) {
                    return false;
                }
                float emit_val =
                    (bucket == 0)
                        ? to
                        : static_cast<float>(static_cast<double>(to) +
                                             static_cast<double>(bucket) * static_cast<double>(safe_step));
                if (clamp_range) {
                    emit_val = std::clamp(emit_val, lo, hi);
                }
                last_bucket = bucket;
                emitted_exact_final = (bucket == 0);
                last_val = emit_val;
                cb(emit_val);
                return true;
            }

            if (std::abs(raw - last_val) <= 1e-5f) {
                return false;
            }
            emitted_exact_final = (std::abs(raw - to) <= 1e-5f);
            const float emit_val = emitted_exact_final ? to : raw;
            last_val = emit_val;
            cb(emit_val);
            return true;
        },
        std::move(on_complete));
}

AnimationHandle AnimationScheduler::StartPoint(
    const PointF& from,
    const PointF& to,
    float duration_ms,
    EasingType easing,
    PointUpdateCallback on_update,
    CompletionCallback on_complete,
    float delay_ms,
    uint64_t owner_tag) {
    if (!on_update) {
        return kInvalidAnimationHandle;
    }
    return EnqueueTrack(
        duration_ms,
        delay_ms,
        easing,
        owner_tag,
        [from, to, cb = std::move(on_update)](float eased_t, bool) -> bool {
            cb(LerpPoint(from, to, eased_t));
            return true;
        },
        std::move(on_complete));
}

AnimationHandle AnimationScheduler::StartRect(
    const RectF& from,
    const RectF& to,
    float duration_ms,
    EasingType easing,
    RectUpdateCallback on_update,
    CompletionCallback on_complete,
    float delay_ms,
    uint64_t owner_tag) {
    if (!on_update) {
        return kInvalidAnimationHandle;
    }
    return EnqueueTrack(
        duration_ms,
        delay_ms,
        easing,
        owner_tag,
        [from, to, cb = std::move(on_update)](float eased_t, bool) -> bool {
            cb(LerpRect(from, to, eased_t));
            return true;
        },
        std::move(on_complete));
}

AnimationHandle AnimationScheduler::StartColor(
    const ColorRgba& from,
    const ColorRgba& to,
    float duration_ms,
    EasingType easing,
    ColorUpdateCallback on_update,
    CompletionCallback on_complete,
    float delay_ms,
    uint64_t owner_tag) {
    if (!on_update) {
        return kInvalidAnimationHandle;
    }
    auto quantize_channel = [](float c) noexcept -> uint8_t {
        return static_cast<uint8_t>(std::lround(std::clamp(c, 0.0f, 1.0f) * 255.0f));
    };
    const uint32_t start_rgba =
        (static_cast<uint32_t>(quantize_channel(from.r)) << 24u) |
        (static_cast<uint32_t>(quantize_channel(from.g)) << 16u) |
        (static_cast<uint32_t>(quantize_channel(from.b)) << 8u) |
        static_cast<uint32_t>(quantize_channel(from.a));
    const uint32_t target_rgba =
        (static_cast<uint32_t>(quantize_channel(to.r)) << 24u) |
        (static_cast<uint32_t>(quantize_channel(to.g)) << 16u) |
        (static_cast<uint32_t>(quantize_channel(to.b)) << 8u) |
        static_cast<uint32_t>(quantize_channel(to.a));
    const bool initially_at_final =
        (start_rgba == target_rgba) &&
        (std::abs(from.r - to.r) <= 1e-4f) &&
        (std::abs(from.g - to.g) <= 1e-4f) &&
        (std::abs(from.b - to.b) <= 1e-4f) &&
        (std::abs(from.a - to.a) <= 1e-4f);
    return EnqueueTrack(
        duration_ms,
        delay_ms,
        easing,
        owner_tag,
        [from,
         to,
         target_rgba,
         emitted_exact_final = initially_at_final,
         last_rgba = start_rgba,
         cb = std::move(on_update)](float eased_t, bool is_final) mutable -> bool {
            if (is_final) {
                if (emitted_exact_final) {
                    return false;
                }
                emitted_exact_final = true;
                last_rgba = target_rgba;
                cb(to);
                return true;
            }
            const ColorRgba c = LerpColor(from, to, eased_t);
            const auto q = [](float ch) noexcept -> uint8_t {
                return static_cast<uint8_t>(std::lround(std::clamp(ch, 0.0f, 1.0f) * 255.0f));
            };
            const uint32_t packed =
                (static_cast<uint32_t>(q(c.r)) << 24u) |
                (static_cast<uint32_t>(q(c.g)) << 16u) |
                (static_cast<uint32_t>(q(c.b)) << 8u) |
                static_cast<uint32_t>(q(c.a));
            if (packed == last_rgba) {
                return false;
            }
            last_rgba = packed;
            emitted_exact_final = (packed == target_rgba);
            cb(emitted_exact_final ? to : c);
            return true;
        },
        std::move(on_complete));
}

AnimationHandle AnimationScheduler::StartTick(
    TickCallback on_tick,
    CompletionCallback on_complete,
    uint64_t owner_tag) {
    if (!on_tick) {
        return kInvalidAnimationHandle;
    }

    const AnimationHandle handle = next_handle_++;
    AnimationTrack track{};
    track.handle = handle;
    track.owner_tag = owner_tag;
    track.elapsed_ms = 0.0f;
    track.delay_ms = 0.0f;
    track.duration_ms = 0.0f;
    track.tick_fn = std::move(on_tick);
    track.on_complete = std::move(on_complete);

    if (is_ticking_) {
        pending_additions_.push_back(std::move(track));
    } else {
        if (!HasActiveAnimations()) {
            has_last_tick_time_ = false;
        }
        animations_.push_back(std::move(track));
        NotifyActiveStateIfChanged();
    }

    return handle;
}

AnimationHandle AnimationScheduler::StartPacedTick(
    PacedTickCallback on_tick,
    CompletionCallback on_complete,
    uint64_t owner_tag) {
    if (!on_tick) {
        return kInvalidAnimationHandle;
    }

    const AnimationHandle handle = next_handle_++;
    AnimationTrack track{};
    track.handle = handle;
    track.owner_tag = owner_tag;
    track.elapsed_ms = 0.0f;
    track.delay_ms = 0.0f;
    track.duration_ms = 0.0f;
    track.paced_tick_fn = std::move(on_tick);
    track.on_complete = std::move(on_complete);

    if (is_ticking_) {
        pending_additions_.push_back(std::move(track));
    } else {
        if (!HasActiveAnimations()) {
            has_last_tick_time_ = false;
        }
        animations_.push_back(std::move(track));
        NotifyActiveStateIfChanged();
    }

    return handle;
}

bool AnimationScheduler::Cancel(AnimationHandle handle, bool invoke_completion) {
    if (handle == kInvalidAnimationHandle) {
        return false;
    }

    auto cancel_in_list = [&](std::vector<AnimationTrack>& list) -> bool {
        for (auto& track : list) {
            if (track.handle == handle && !track.cancelled) {
                track.cancelled = true;
                if (invoke_completion && track.on_complete) {
                    auto cb = std::move(track.on_complete);
                    cb(false);
                }
                return true;
            }
        }
        return false;
    };

    bool found = cancel_in_list(animations_);
    if (!found) {
        found = cancel_in_list(pending_additions_);
    }

    if (!is_ticking_) {
        std::erase_if(animations_, [](const AnimationTrack& t) { return t.cancelled; });
        std::erase_if(pending_additions_, [](const AnimationTrack& t) { return t.cancelled; });
        NotifyActiveStateIfChanged();
    }
    return found;
}

void AnimationScheduler::CancelByOwnerTag(uint64_t owner_tag, bool invoke_completion) {
    if (owner_tag == 0) {
        return;
    }

    std::vector<CompletionCallback> callbacks;
    auto cancel_matching = [&](std::vector<AnimationTrack>& list) {
        for (auto& track : list) {
            if (track.owner_tag == owner_tag && !track.cancelled) {
                track.cancelled = true;
                if (invoke_completion && track.on_complete) {
                    callbacks.push_back(std::move(track.on_complete));
                }
            }
        }
    };

    cancel_matching(animations_);
    cancel_matching(pending_additions_);

    for (auto& cb : callbacks) {
        if (cb) {
            cb(false);
        }
    }

    if (!is_ticking_) {
        std::erase_if(animations_, [](const AnimationTrack& t) { return t.cancelled; });
        std::erase_if(pending_additions_, [](const AnimationTrack& t) { return t.cancelled; });
        NotifyActiveStateIfChanged();
    }
}

void AnimationScheduler::CancelAll(bool invoke_completion) {
    std::vector<CompletionCallback> callbacks;
    auto cancel_all_in = [&](std::vector<AnimationTrack>& list) {
        for (auto& track : list) {
            if (!track.cancelled) {
                track.cancelled = true;
                if (invoke_completion && track.on_complete) {
                    callbacks.push_back(std::move(track.on_complete));
                }
            }
        }
    };

    cancel_all_in(animations_);
    cancel_all_in(pending_additions_);

    for (auto& cb : callbacks) {
        if (cb) {
            cb(false);
        }
    }

    if (!is_ticking_) {
        std::erase_if(animations_, [](const AnimationTrack& t) { return t.cancelled; });
        std::erase_if(pending_additions_, [](const AnimationTrack& t) { return t.cancelled; });
        NotifyActiveStateIfChanged();
    }
}

bool AnimationScheduler::IsRunning(AnimationHandle handle) const noexcept {
    if (handle == kInvalidAnimationHandle) {
        return false;
    }
    for (const auto& track : animations_) {
        if (track.handle == handle && !track.cancelled) {
            return true;
        }
    }
    for (const auto& track : pending_additions_) {
        if (track.handle == handle && !track.cancelled) {
            return true;
        }
    }
    return false;
}

void AnimationScheduler::ResetClock() noexcept {
    has_last_tick_time_ = false;
}

bool AnimationScheduler::TickVSync() {
    const auto now = std::chrono::steady_clock::now();
    float delta_ms = 16.667f; // Default ~60Hz first step
    if (has_last_tick_time_) {
        const std::chrono::duration<float, std::milli> elapsed = now - last_tick_time_;
        delta_ms = std::clamp(elapsed.count(), 0.1f, 100.0f);
    }
    last_tick_time_ = now;
    has_last_tick_time_ = true;

    const bool active = Tick(delta_ms);
    if (!HasActiveAnimations()) {
        has_last_tick_time_ = false;
    }
    return active;
}

bool AnimationScheduler::Tick(float delta_ms) {
    if (!pending_additions_.empty()) {
        for (auto& item : pending_additions_) {
            if (!item.cancelled) {
                animations_.push_back(std::move(item));
            }
        }
        pending_additions_.clear();
    }

    std::erase_if(animations_, [](const AnimationTrack& t) { return t.cancelled; });

    if (animations_.empty()) {
        NotifyActiveStateIfChanged();
        return false;
    }

    delta_ms = (std::max)(0.0f, delta_ms);
    is_ticking_ = true;

    bool any_updated = false;
    std::vector<CompletionCallback> completed_callbacks;

    for (auto& track : animations_) {
        if (track.cancelled) {
            continue;
        }

        if (track.paced_tick_fn) {
            track.elapsed_ms += delta_ms;
            track.started = true;
            const TickResult res = track.paced_tick_fn(delta_ms);
            if (res == TickResult::ContinueAndRender || res == TickResult::StopAndRender) {
                any_updated = true;
            }
            const bool keep_running =
                (res == TickResult::ContinueAndRender || res == TickResult::ContinueSkipRender);
            if (!keep_running && !track.cancelled) {
                track.cancelled = true;
                if (track.on_complete) {
                    completed_callbacks.push_back(std::move(track.on_complete));
                }
            }
            continue;
        }

        if (track.tick_fn) {
            track.elapsed_ms += delta_ms;
            track.started = true;
            const bool keep_running = track.tick_fn(delta_ms);
            any_updated = true;
            if (!keep_running && !track.cancelled) {
                track.cancelled = true;
                if (track.on_complete) {
                    completed_callbacks.push_back(std::move(track.on_complete));
                }
            }
            continue;
        }

        track.elapsed_ms += delta_ms;
        if (track.elapsed_ms < track.delay_ms) {
            continue;
        }

        // When a delayed visual transition (e.g., SliderControl fade after hold_ms) crosses
        // delay_ms on a coarse 60ms delay timer tick, clamp the initial overshoot so VSync
        // starts the transition cleanly without an abrupt first-frame pop.
        // Preserve immediate completion for pure delay-timer hacks (duration <= 1ms) & Power Saver.
        if (!track.started && track.delay_ms > 0.0f && track.duration_ms > 1.0f &&
            (track.elapsed_ms - track.delay_ms) > 16.667f) {
            track.elapsed_ms = track.delay_ms;
        }

        const float active_ms = track.elapsed_ms - track.delay_ms;
        const float raw_t = std::clamp(active_ms / track.duration_ms, 0.0f, 1.0f);
        const bool is_final = (raw_t >= 1.0f);
        const float eased_t = EvaluateEasing(track.easing, raw_t);

        track.started = true;
        if (track.evaluate_fn) {
            if (track.evaluate_fn(eased_t, is_final)) {
                any_updated = true;
            }
        }

        if (is_final) {
            track.cancelled = true;
            if (track.on_complete) {
                completed_callbacks.push_back(std::move(track.on_complete));
            }
        }
    }

    is_ticking_ = false;

    std::erase_if(animations_, [](const AnimationTrack& t) { return t.cancelled; });

    if (!pending_additions_.empty()) {
        for (auto& item : pending_additions_) {
            if (!item.cancelled) {
                animations_.push_back(std::move(item));
            }
        }
        pending_additions_.clear();
    }

    for (auto& cb : completed_callbacks) {
        if (cb) {
            cb(true);
        }
    }

    std::erase_if(animations_, [](const AnimationTrack& t) { return t.cancelled; });

    if (any_updated && invalidation_callback_) {
        auto inv = invalidation_callback_;
        inv();
    }

    NotifyActiveStateIfChanged();
    return any_updated;
}

} // namespace liteshell::ui
