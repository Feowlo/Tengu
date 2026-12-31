// EglantinePS5 - The launcher's rumble on the controller that drives the menu.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pad_haptics.h"
#include "pe/audio/cue_feel.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <span>
#include <thread>

namespace pe::ps5
{

// The menu's patterns (pe/audio/cue_feel.hpp) for a pad_haptics.h stream: the controller's vibration
// port, or its two motors where there is none.
//
// Opening and closing the port and setting the motors block, so a thread of its own does them; the
// launcher's thread only leaves a pattern and goes on. The port is open while the setting is on
// and the launcher runs. stop() has closed it when it returns: called before the pad's handle is
// closed, it leaves a game nothing to clash with.
class MenuRumble final : private Eden::HapticSource
{
  public:
    MenuRumble() = default;
    MenuRumble(const MenuRumble &) = delete;
    MenuRumble &operator=(const MenuRumble &) = delete;
    ~MenuRumble();

    // The pad stays the caller's. false: no thread to be had, no rumble.
    bool start(int user, int pad_handle, audio::FeelStrength strength);
    void set_strength(audio::FeelStrength strength);
    // A frame's cues, beside their sounds.
    void play(std::span<const audio::CueEvent> events);
    // Something is still to be felt (a game waits for it, within reason).
    bool playing() const;
    void stop();

  private:
    // A pattern left while the port was still opening is felt if it is not older than this.
    static constexpr std::int64_t kStale = 150'000'000;
    // Refused this often (2.1 s apart: HapticStream tries no sooner), the port is left alone until
    // the setting changes.
    static constexpr int kTries = 5;
    static constexpr std::chrono::milliseconds kRetry{2100};

    void run();
    void take();
    void Render(std::int64_t now_ns, std::uint32_t frames, std::int16_t *s16_out, float *f32_out) override;
    Eden::MotorLevels TakeMotors() override;
    Eden::MotorLevels HeldMotors() const override
    {
        return {}; // a pulse is not held: a port that fails leaves the motors still
    }
    void Restart() override
    {
    }
    void Silence() override;

    // From the launcher's thread to whoever plays (the port's thread, else this one's).
    std::array<audio::FeelHit, 16> hits_{};
    std::atomic<std::uint32_t> written_{0}, read_{0};
    std::atomic<bool> busy_{false};
    audio::FeelVoices voices_;

    audio::FeelChooser chooser_;
    audio::FeelStrength strength_ = audio::FeelStrength::off; // the launcher's thread's
    int user_ = -1;
    int pad_ = -1;

    std::mutex mutex_;
    std::condition_variable wake_;
    bool on_ = false, stop_ = false, woken_ = false; // guarded by mutex_
    std::thread thread_;
};

} // namespace pe::ps5
