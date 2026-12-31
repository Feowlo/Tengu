// EglantinePS5 - The launcher's rumble on the controller that drives the menu.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/platform/menu_rumble.hpp"

#include "audio_out_init.h"

#include <chrono>
#include <cstdio>

namespace pe::ps5
{

MenuRumble::~MenuRumble()
{
    stop();
}

bool MenuRumble::start(int user, int pad_handle, audio::FeelStrength strength)
{
    if (thread_.joinable() || pad_handle < 0)
        return false;
    user_ = user;
    pad_ = pad_handle;
    strength_ = strength;
    on_ = strength != audio::FeelStrength::off;
    stop_ = woken_ = false;
    try
    {
        thread_ = std::thread([this] { run(); });
    }
    catch (...)
    {
        return false;
    }
    return true;
}

void MenuRumble::set_strength(audio::FeelStrength strength)
{
    if (strength == strength_)
        return;
    strength_ = strength;
    {
        std::scoped_lock lock(mutex_);
        on_ = strength != audio::FeelStrength::off;
        woken_ = true;
    }
    wake_.notify_one();
}

void MenuRumble::play(std::span<const audio::CueEvent> events)
{
    if (events.empty() || !thread_.joinable())
        return;
    const audio::FeelHit hit = chooser_.choose(events, strength_, Eden::RumbleClock());
    if (hit.feel == audio::Feel::none)
        return;
    const std::uint32_t at = written_.load(std::memory_order_relaxed);
    if (at - read_.load(std::memory_order_acquire) >= hits_.size())
        return; // nobody takes them: neither port nor motors
    hits_[at % hits_.size()] = hit;
    written_.store(at + 1, std::memory_order_release);
    // For the motors; the port's thread looks by itself with every block.
    {
        std::scoped_lock lock(mutex_);
        woken_ = true;
    }
    wake_.notify_one();
}

bool MenuRumble::playing() const
{
    return thread_.joinable() && (written_.load(std::memory_order_acquire) != read_.load(std::memory_order_acquire) ||
                                  busy_.load(std::memory_order_acquire));
}

void MenuRumble::stop()
{
    if (!thread_.joinable())
        return;
    {
        std::scoped_lock lock(mutex_);
        stop_ = true;
    }
    wake_.notify_one();
    thread_.join();
    pad_ = -1;
}

// The stream's "pad poll thread" (pad_haptics.h): the only one that opens, retries and closes it.
void MenuRumble::run()
{
    Eden::HapticStream stream(*this);
    bool open = false;
    int tries = 0, route = -1;
    std::chrono::steady_clock::time_point tried;
    std::unique_lock lock(mutex_);
    while (!stop_)
    {
        const bool on = on_;
        woken_ = false;
        lock.unlock();
        if (on && !open)
        {
            (void)stream.Ensure(user_, pad_);
            open = true;
            tries = 1;
            tried = std::chrono::steady_clock::now();
        }
        else if (!on && open)
        {
            stream.Stop();
            open = false;
            route = -1;
        }
        bool pulsing = false, retry = false;
        if (open)
        {
            if (stream.Active())
                tries = 0;
            else
            {
                if (const auto now = std::chrono::steady_clock::now(); tries < kTries && now - tried >= kRetry)
                {
                    stream.RetryTick();
                    ++tries;
                    tried = now;
                }
                (void)stream.PollMotors();
                pulsing = busy_.load(std::memory_order_relaxed);
                retry = tries < kTries;
            }
            if (const int now = stream.Active() ? 1 : 0; now != route)
            {
                route = now;
                const auto stats = stream.GetStats();
                std::fprintf(stderr, "EDEN_MENU_RUMBLE route=%s port=%d format=%s fallbacks=%llu vibration_ports=%d\n",
                             now ? "pcm" : "motors", stats.port, stats.float_format ? "f32" : "s16",
                             static_cast<unsigned long long>(stats.fallbacks),
                             Eden::AudioPortsOpen(Eden::AudioPortKind::Vibration));
            }
        }
        lock.lock();
        const auto called = [this] { return stop_ || woken_; };
        if (pulsing)
            wake_.wait_for(lock, std::chrono::milliseconds(4), called);
        else if (!retry)
            wake_.wait(lock, called);
        else
            wake_.wait_until(lock, tried + kRetry, called);
    }
    lock.unlock();
    if (!open)
        return;
    const auto stats = stream.GetStats();
    stream.Stop();
    std::fprintf(stderr, "EDEN_MENU_RUMBLE closed: blocks=%llu errors=%llu fallbacks=%llu vibration_ports=%d\n",
                 static_cast<unsigned long long>(stats.outputs), static_cast<unsigned long long>(stats.output_errors),
                 static_cast<unsigned long long>(stats.fallbacks),
                 Eden::AudioPortsOpen(Eden::AudioPortKind::Vibration));
}

void MenuRumble::take()
{
    std::uint32_t at = read_.load(std::memory_order_relaxed);
    const std::uint32_t end = written_.load(std::memory_order_acquire);
    if (at == end)
        return;
    busy_.store(true, std::memory_order_release); // before the hits are gone from the ring (playing)
    const std::int64_t now = Eden::RumbleClock();
    for (; at != end; ++at)
        if (const audio::FeelHit &hit = hits_[at % hits_.size()]; now - hit.time_ns < kStale)
            voices_.start(hit);
    read_.store(at, std::memory_order_release);
}

void MenuRumble::Render(std::int64_t, std::uint32_t frames, std::int16_t *s16_out, float *f32_out)
{
    take();
    voices_.render(s16_out, frames);
    if (f32_out)
        for (std::uint32_t i = 0; i < 2 * frames; ++i)
            f32_out[i] = s16_out[i] / 32768.0f;
    busy_.store(voices_.active(), std::memory_order_release);
}

Eden::MotorLevels MenuRumble::TakeMotors()
{
    take();
    const audio::FeelMotors levels = voices_.motors(Eden::RumbleClock());
    busy_.store(voices_.active(), std::memory_order_release);
    return {.large = levels.large, .small = levels.small};
}

void MenuRumble::Silence()
{
    voices_.clear();
    busy_.store(false, std::memory_order_release);
}

} // namespace pe::ps5
