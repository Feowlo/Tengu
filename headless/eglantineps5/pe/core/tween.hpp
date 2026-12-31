// EglantinePS5 - Easing curves and springs for UI motion.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cmath>

namespace pe::tween
{

inline float clamp01(float t)
{
    return std::clamp(t, 0.0f, 1.0f);
}
inline float cubic_out(float t)
{
    t = clamp01(t);
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}
inline float cubic_in_out(float t)
{
    t = clamp01(t);
    return t < 0.5f ? 4.0f * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;
}
inline float expo_out(float t)
{
    t = clamp01(t);
    return t >= 1.0f ? 1.0f : 1.0f - std::pow(2.0f, -10.0f * t);
}
// Overshoots slightly before settling (card pops, star bursts).
inline float back_out(float t)
{
    t = clamp01(t);
    constexpr float c1 = 1.70158f;
    constexpr float c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}
// Steeper ease-outs: most of the way in the first frames, then a short settle with no overshoot.
inline float quart_out(float t)
{
    t = clamp01(t);
    const float u = 1.0f - t;
    return 1.0f - u * u * u * u;
}
inline float quint_out(float t)
{
    t = clamp01(t);
    const float u = 1.0f - t;
    return 1.0f - u * u * u * u * u;
}
inline float lerp(float a, float b, float t)
{
    return a + (b - a) * t;
}

// A CSS-style cubic-bezier(x1, y1, x2, y2) easing at t (the curve's x solved for t by Newton's
// method, bisection when it stalls). x1 and x2 are in 0..1.
inline float cubic_bezier(float x1, float y1, float x2, float y2, float t)
{
    t = clamp01(t);
    if (t <= 0.0f || t >= 1.0f)
        return t;
    const auto bx = [&](float u) { return ((1.0f - 3.0f * x2 + 3.0f * x1) * u + (3.0f * x2 - 6.0f * x1)) * u * u + 3.0f * x1 * u; };
    const auto by = [&](float u) { return ((1.0f - 3.0f * y2 + 3.0f * y1) * u + (3.0f * y2 - 6.0f * y1)) * u * u + 3.0f * y1 * u; };
    const auto dx = [&](float u) { return 3.0f * (1.0f - 3.0f * x2 + 3.0f * x1) * u * u + 2.0f * (3.0f * x2 - 6.0f * x1) * u + 3.0f * x1; };
    float u = t;
    for (int i = 0; i < 8; ++i)
    {
        const float err = bx(u) - t;
        if (std::fabs(err) < 1e-5f)
            return by(u);
        const float d = dx(u);
        if (std::fabs(d) < 1e-6f)
            break;
        u -= err / d;
    }
    float low = 0.0f, high = 1.0f;
    u = t;
    for (int i = 0; i < 24; ++i)
    {
        (bx(u) < t ? low : high) = u;
        u = 0.5f * (low + high);
    }
    return by(u);
}

// The step response of a damped spring at `seconds` (0 -> 1): angular frequency omega (rad/s),
// damping ratio zeta (under 1 overshoots by exp(-pi zeta / sqrt(1 - zeta^2))).
inline float spring_step(float omega, float zeta, float seconds)
{
    if (seconds <= 0.0f)
        return 0.0f;
    if (zeta >= 0.999f)
    {
        const float w = omega * seconds;
        return 1.0f - (1.0f + w) * std::exp(-w);
    }
    const float wd = omega * std::sqrt(1.0f - zeta * zeta);
    const float e = std::exp(-zeta * omega * seconds);
    return 1.0f - e * (std::cos(wd * seconds) + zeta * omega / wd * std::sin(wd * seconds));
}

// A spring of any damping toward a target (zeta under 1 overshoots), keeping its velocity when
// the target changes: the focus springs. Stepped in slices of at most 1/600 s.
// A value going to a target in a fixed time, starting and arriving at rest (smoothstep: the way
// there played backwards is the way back). A new target on the way keeps the speed it has.
struct Slide
{
    float value = 0.0f;
    float velocity = 0.0f; // per second
    float target = 0.0f;

    void snap(float v)
    {
        value = target = v;
        velocity = 0.0f;
        t_ = 1.0f;
    }
    void to(float v)
    {
        target = v;
        from_ = value;
        speed_ = velocity;
        t_ = 0.0f;
    }
    // The same, leaving at once and only easing in (cubic_out over `seconds`, which update() is to be given): a move that
    // answers a press.
    void fly(float v, float seconds)
    {
        velocity = 3.0f * (v - value) / seconds;
        to(v);
    }
    void update(float dt, float seconds)
    {
        if (t_ >= 1.0f)
            return;
        t_ += dt / seconds;
        if (t_ >= 1.0f)
            return snap(target);
        // A cubic Hermite from (from_, speed_) to (target, 0).
        const float t = t_, d = target - from_, m = speed_ * seconds;
        value = from_ + d * t * t * (3.0f - 2.0f * t) + m * t * (1.0f - t) * (1.0f - t);
        velocity = (d * 6.0f * t * (1.0f - t) + m * (1.0f - t) * (1.0f - 3.0f * t)) / seconds;
    }

  private:
    float from_ = 0.0f;
    float speed_ = 0.0f;
    float t_ = 1.0f;
};

struct DampedSpring
{
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;

    void snap(float v)
    {
        value = target = v;
        velocity = 0.0f;
    }
    void update(float dt, float omega, float zeta)
    {
        if (settled())
            return;
        const int steps = std::max(1, static_cast<int>(std::ceil(dt * 600.0f)));
        const float h = dt / static_cast<float>(steps);
        for (int i = 0; i < steps; ++i)
        {
            const float a = -omega * omega * (value - target) - 2.0f * zeta * omega * velocity;
            velocity += a * h;
            value += velocity * h;
        }
        // Within a hundredth (of a pixel, or of a 0..1 amount) and nearly still: there.
        if (std::fabs(value - target) < 0.01f && std::fabs(velocity) < 0.05f)
            snap(target);
    }
    bool settled() const
    {
        return value == target && velocity == 0.0f;
    }
};

// A value that moves to its target over a fixed time on an easing curve (the focus snap). A new
// target while it moves starts a new move from where it is, so a quick second press turns it at
// once instead of queueing behind the first.
struct Snap
{
    float value = 0.0f;
    float from = 0.0f;
    float target = 0.0f;
    float elapsed = 0.0f;
    float duration = 0.0f;

    void snap(float v)
    {
        value = from = target = v;
        elapsed = duration = 0.0f;
    }
    void to(float v, float seconds)
    {
        if (v == target && moving())
            return;
        from = value;
        target = v;
        elapsed = 0.0f;
        duration = seconds;
        if (seconds <= 0.0f || from == target)
            snap(v);
    }
    // A target that moved a little (the item it goes to is growing): keeps the clock, so the move
    // still lands when it would have, at the new place. `eased` is the curve at the current time.
    void retarget(float v, float eased)
    {
        if (!moving() || eased >= 0.95f)
        {
            to(v, moving() ? duration - elapsed : 0.0f);
            return;
        }
        // value = from + (target - from) * eased, kept as it is with the new target.
        from = (value - v * eased) / (1.0f - eased);
        target = v;
    }
    float progress() const
    {
        return duration > 0.0f ? clamp01(elapsed / duration) : 1.0f;
    }
    void update(float dt, float (*curve)(float))
    {
        if (!moving())
            return;
        elapsed += dt;
        if (elapsed >= duration)
        {
            snap(target);
            return;
        }
        value = lerp(from, target, curve(elapsed / duration));
    }
    bool moving() const
    {
        return duration > 0.0f && elapsed < duration;
    }
    bool settled() const
    {
        return !moving();
    }
};

// Critically damped spring toward a target; frame-rate independent.
struct Spring
{
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;

    void snap(float v)
    {
        value = target = v;
        velocity = 0.0f;
    }
    // omega ~ responsiveness (rad/s): 12 snappy, 6 soft.
    void update(float dt, float omega = 12.0f)
    {
        // Exact solution of the critically damped oscillator over dt.
        const float x = value - target;
        const float e = std::exp(-omega * dt);
        const float next_x = (x + (velocity + omega * x) * dt) * e;
        velocity = (velocity - omega * (velocity + omega * x) * dt) * e;
        value = target + next_x;
        if (std::fabs(value - target) < 1e-4f && std::fabs(velocity) < 1e-3f)
            snap(target);
    }
    bool settled() const
    {
        return value == target && velocity == 0.0f;
    }
};

// Sends a critically damped spring to a target with the speed that makes its way an ease-out, 1 - exp(-omega t): from rest a
// spring starts slowly, and what answers a press is to be on its way in the first frame.
template <class S> void kick(S &spring, float target, float omega)
{
    if (target == spring.target)
        return;
    spring.target = target;
    spring.velocity = omega * (target - spring.value);
}

// A one-shot timeline value: 0 -> 1 over duration seconds.
struct Timer
{
    float elapsed = 0.0f;
    float duration = 0.25f;
    bool running = false;

    void start(float seconds)
    {
        elapsed = 0.0f;
        duration = seconds;
        running = true;
    }
    void update(float dt)
    {
        if (!running)
            return;
        elapsed += dt;
        if (elapsed >= duration)
        {
            elapsed = duration;
            running = false;
        }
    }
    float progress() const
    {
        return duration > 0.0f ? clamp01(elapsed / duration) : 1.0f;
    }
};

} // namespace pe::tween
