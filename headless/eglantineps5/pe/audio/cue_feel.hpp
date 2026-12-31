// EglantinePS5 - What each launcher cue feels like in the controller.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pe/audio/sounds.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace pe::audio
{

// Settings > Controls > Menu vibration.
enum class FeelStrength : std::uint8_t
{
    off,
    light,
    normal,
    strong,
};

// The patterns: one per kind of action, two or three where the direction or the result matters
// (docs/DESIGN-LANGUAGE.md, Motion and sound, says which is which).
enum class Feel : std::uint8_t
{
    none,
    tick,       // the highlight moved
    click,      // a choice confirmed
    back,       // back
    sweep,      // a page: from one hand to the other
    toggle_on,  // two rising ticks
    toggle_off, // two falling ticks
    toggle,     // changed, neither on nor off
    detent,     // a level's step
    stop,       // a level's end
    open,       // a screen opened
    rise,       // a dialog rose
    fall,       // a dialog closed
    bump,       // the end of a list
    knock,      // refused
    saved,      // stored
    launch,     // a game starts
    notify,     // a message
    unlock,     // an achievement earned in a game, over the game's own rumble (achievement_popup.h)
    count,
};
constexpr std::size_t kFeelCount = static_cast<std::size_t>(Feel::count);
const char *feel_name(Feel feel);
float feel_seconds(Feel feel);
float feel_gain(FeelStrength strength); // 0 (off) to 1 (strong)

struct FeelHit
{
    Feel feel = Feel::none;
    float gain = 1.0f;
    float side = 1.0f; // -1 mirrors the pattern left to right, 0 keeps it in the middle
    std::int64_t time_ns = 0;
};

// Which pattern a frame's cues ask for. On the thread that asks for the cues.
class FeelChooser
{
  public:
    // Moves closer together than this are felt as one; closer than kRunning they are lighter
    // (the running of DESIGN-LANGUAGE.md: a held direction repeats every 110 ms).
    static constexpr std::int64_t kShortest = 60'000'000;
    static constexpr std::int64_t kRunning = 240'000'000;

    // One pattern a frame, the one that says most. What the player did not cause is not felt,
    // but for a message and a game starting. Feel::none: nothing.
    FeelHit choose(std::span<const CueEvent> events, FeelStrength strength, std::int64_t now_ns);

  private:
    std::int64_t last_tick_ = -kRunning;
};

// The classic two motors, for a controller without its actuators' audio.
struct FeelMotors
{
    std::uint8_t large = 0;
    std::uint8_t small = 0;
};

// A pattern on its own, at Strong: stereo at 48 kHz.
std::vector<std::int16_t> feel_pcm(Feel feel);

// The patterns being felt, drawn as they are played: sines under an envelope that starts and ends at
// zero. No allocation; used by one thread at a time.
class FeelVoices
{
  public:
    void start(const FeelHit &hit);
    // Stereo at 48 kHz: left actuator, right actuator. Adds nothing outside a pattern: zeros.
    void render(std::int16_t *out, std::uint32_t frames);
    // The motors for this moment: a pulse for what they can say, nothing where they would only buzz.
    FeelMotors motors(std::int64_t now_ns);
    bool active() const;
    void clear();

  private:
    static constexpr std::size_t kNotes = 4;
    struct Voice
    {
        FeelHit hit;
        std::uint32_t frame = 0;
        std::array<double, kNotes> phase{};
    };
    std::array<Voice, 4> voices_{};
};

} // namespace pe::audio
