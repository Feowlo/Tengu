// EglantinePS5 - What each launcher cue feels like in the controller.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pe/audio/cue_feel.hpp"

#include "pe/audio/mixer.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace pe::audio
{

namespace
{

// A sine that glides from one frequency to the other: up in `attack`, full for `hold`, away in
// `decay` (milliseconds). Where: -1 the left actuator, 0 both, 1 the right, moving along with it.
struct Note
{
    float at, attack, hold, decay;
    float from_hz, to_hz;
    float level; // of full scale, at Strong
    float from_side = 0.0f, to_side = 0.0f;
    float length() const
    {
        return attack + hold + decay;
    }
};

// The motors turn up slowly and have no pitch: pulses of 30 ms and more, else nothing.
struct Pulse
{
    float at, length;
    std::uint8_t large, small;
};

struct Pattern
{
    const char *name;
    std::array<Note, 4> notes;
    std::array<Pulse, 4> pulses;
};

constexpr std::array<Pattern, kFeelCount> kPatterns{{
    {"none", {}, {}},
    // Barely there: two waves, a little towards the side the move went to.
    {"tick", {{{0, 1.5f, 0, 14, 210, 170, 0.32f, 0.35f, 0.35f}}}, {}},
    // One firm edge with a body under it.
    {"click", {{{0, 1, 2, 26, 190, 95, 0.80f}, {0, 0.5f, 0, 5, 330, 260, 0.20f}}}, {{{0, 35, 0, 150}}}},
    // The same, softer and lower: something put down.
    {"back", {{{0, 3, 2, 42, 115, 65, 0.55f}}}, {{{0, 45, 90, 0}}}},
    // Across the hands, and it lands on the side it went to.
    {"sweep",
     {{{0, 14, 46, 50, 115, 170, 0.45f, -1, 1}, {98, 1, 0, 16, 200, 150, 0.36f, 1, 1}}},
     {{{0, 40, 60, 0}, {55, 40, 0, 90}}}},
    {"toggle_on", {{{0, 1, 0, 14, 135, 145, 0.40f}, {62, 1, 0, 20, 215, 200, 0.62f}}}, {{{0, 32, 0, 80}, {75, 36, 0, 160}}}},
    {"toggle_off", {{{0, 1, 0, 14, 215, 200, 0.50f}, {62, 1, 0, 24, 130, 100, 0.48f}}}, {{{0, 32, 0, 140}, {75, 40, 80, 0}}}},
    {"toggle", {{{0, 1, 1, 22, 170, 125, 0.55f}}}, {{{0, 35, 0, 120}}}},
    {"detent", {{{0, 1, 0, 9, 250, 225, 0.30f}}}, {}},
    {"stop", {{{0, 1, 0, 9, 250, 225, 0.30f}, {9, 2, 4, 32, 85, 58, 0.65f}}}, {{{0, 42, 110, 0}}}},
    {"open", {{{0, 26, 16, 45, 110, 170, 0.34f}}}, {}},
    {"rise", {{{0, 48, 12, 50, 90, 185, 0.44f}}}, {}},
    {"fall", {{{0, 9, 8, 78, 175, 78, 0.38f}}}, {}},
    // Dull: low, no edge.
    {"bump", {{{0, 4, 6, 42, 72, 50, 0.62f, 0.4f, 0.4f}}}, {{{0, 42, 120, 0}}}},
    {"knock", {{{0, 1.5f, 6, 24, 125, 85, 0.82f}, {95, 1.5f, 6, 28, 115, 75, 0.68f}}}, {{{0, 45, 170, 0}, {110, 45, 150, 0}}}},
    {"saved", {{{0, 42, 26, 115, 150, 160, 0.40f}}}, {{{0, 90, 0, 60}}}},
    // It gathers for half a second, then lands.
    {"launch",
     {{{0, 470, 24, 40, 58, 150, 0.72f}, {522, 2, 12, 96, 95, 44, 1.0f}, {522, 0.5f, 0, 7, 260, 200, 0.22f}}},
     {{{0, 200, 45, 0}, {200, 180, 95, 40}, {380, 130, 160, 90}, {530, 90, 255, 190}}}},
    // Left, right, both, each higher: a small cheer.
    {"notify",
     {{{0, 1, 0, 20, 160, 150, 0.42f, -0.6f, -0.6f},
       {85, 1, 0, 20, 200, 190, 0.48f, 0.6f, 0.6f},
       {170, 2, 6, 60, 250, 235, 0.60f}}},
     {{{0, 35, 0, 90}, {85, 35, 0, 120}, {175, 60, 70, 170}}}},
    // The same cheer over a game: lighter and rounder, and long enough to be told from the game's.
    {"unlock",
     {{{0, 8, 10, 55, 150, 165, 0.30f, -0.8f, -0.8f},
       {105, 8, 10, 55, 190, 205, 0.34f, 0.8f, 0.8f},
       {210, 10, 20, 110, 235, 265, 0.40f}}},
     {{{0, 45, 0, 110}}}},
}};

const Pattern &pattern_of(Feel feel)
{
    return kPatterns[feel < Feel::count ? static_cast<std::size_t>(feel) : 0];
}

float milliseconds_of(const Pattern &pattern)
{
    float end = 0.0f;
    for (const Note &note : pattern.notes)
        end = std::max(end, note.at + note.length());
    return end;
}

// 0 to 1 and back to 0, flat at both ends of the note: nothing clicks.
float envelope(const Note &note, float ms)
{
    if (ms < note.attack)
    {
        const float x = ms / note.attack;
        return x * x * (3.0f - 2.0f * x);
    }
    ms -= note.attack + note.hold;
    if (ms <= 0.0f)
        return 1.0f;
    if (ms >= note.decay)
        return 0.0f;
    const float x = 1.0f - ms / note.decay;
    return x * x;
}

struct Said
{
    Feel feel = Feel::none;
    int weight = 0; // of a frame's cues the heaviest is felt
};

Said said_by(const CueEvent &event)
{
    switch (event.cue)
    {
    case Cue::focus:
        return {Feel::tick, 1};
    case Cue::slider:
        return {event.way > 1 || event.way < -1 ? Feel::stop : Feel::detent, 2};
    case Cue::select:
        return {Feel::click, 3};
    case Cue::back:
        return {Feel::back, 3};
    case Cue::page:
        return {Feel::sweep, 4};
    case Cue::open:
        return {Feel::open, 4};
    case Cue::modal_open:
        return {Feel::rise, 4};
    case Cue::modal_close:
        return {Feel::fall, 4};
    case Cue::boundary:
        return {Feel::bump, 5};
    case Cue::toggle:
        return {event.way > 0 ? Feel::toggle_on : event.way < 0 ? Feel::toggle_off : Feel::toggle, 5};
    case Cue::saved:
        return {Feel::saved, 6};
    case Cue::notify:
        return {Feel::notify, 7};
    case Cue::error:
        return {Feel::knock, 8};
    case Cue::launch:
        return {Feel::launch, 9};
    case Cue::welcome: // the launcher came by itself
    case Cue::resume:
    case Cue::count:
        break;
    }
    return {};
}

} // namespace

float feel_gain(FeelStrength strength)
{
    switch (strength)
    {
    case FeelStrength::off:
        return 0.0f;
    case FeelStrength::light:
        return 0.42f;
    case FeelStrength::normal:
        return 0.70f;
    case FeelStrength::strong:
        return 1.0f;
    }
    return 0.0f;
}

const char *feel_name(Feel feel)
{
    return pattern_of(feel).name;
}

float feel_seconds(Feel feel)
{
    return milliseconds_of(pattern_of(feel)) / 1000.0f;
}

FeelHit FeelChooser::choose(std::span<const CueEvent> events, FeelStrength strength, std::int64_t now_ns)
{
    Said best;
    int way = 0;
    for (const CueEvent &event : events)
    {
        if (!event.pressed && event.cue != Cue::notify && event.cue != Cue::launch)
            continue;
        if (const Said said = said_by(event); said.weight > best.weight)
        {
            best = said;
            way = event.way;
        }
    }
    FeelHit hit{best.feel, feel_gain(strength), 1.0f, now_ns};
    if (best.feel == Feel::none || hit.gain <= 0.0f)
        return {};
    if (best.feel == Feel::tick || best.feel == Feel::detent)
    {
        const std::int64_t since = now_ns - last_tick_;
        if (since < kShortest)
            return {};
        last_tick_ = now_ns;
        if (since < kRunning)
            hit.gain *= 0.55f;
    }
    if (best.feel == Feel::tick || best.feel == Feel::bump)
        hit.side = static_cast<float>(way);
    else if (best.feel == Feel::sweep && way < 0)
        hit.side = -1.0f;
    return hit;
}

std::vector<std::int16_t> feel_pcm(Feel feel)
{
    FeelVoices voices;
    voices.start({feel});
    const auto frames = static_cast<std::uint32_t>(std::ceil(feel_seconds(feel) * kSampleRate)) + 1;
    std::vector<std::int16_t> pcm(2 * static_cast<std::size_t>(frames));
    voices.render(pcm.data(), frames);
    return pcm;
}

void FeelVoices::start(const FeelHit &hit)
{
    if (hit.feel == Feel::none)
        return;
    // All in use: this one is not felt. Cutting another short would click.
    for (Voice &voice : voices_)
        if (voice.hit.feel == Feel::none)
        {
            voice = {};
            voice.hit = hit;
            return;
        }
}

void FeelVoices::render(std::int16_t *out, std::uint32_t frames)
{
    std::fill_n(out, 2 * static_cast<std::size_t>(frames), std::int16_t{0});
    if (!active())
        return;
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    constexpr float kFullScale = 32700.0f;
    for (std::uint32_t i = 0; i < frames; ++i)
    {
        float left = 0.0f, right = 0.0f, left_level = 0.0f, right_level = 0.0f;
        for (Voice &voice : voices_)
        {
            if (voice.hit.feel == Feel::none)
                continue;
            const Pattern &pattern = pattern_of(voice.hit.feel);
            const float now = static_cast<float>(voice.frame++) * 1000.0f / kSampleRate;
            bool over = true;
            for (std::size_t n = 0; n < pattern.notes.size(); ++n)
            {
                const Note &note = pattern.notes[n];
                const float length = note.length(), ms = now - note.at;
                if (length <= 0.0f || ms >= length)
                    continue;
                over = false;
                if (ms < 0.0f)
                    continue;
                const float along = ms / length;
                const float level = envelope(note, ms) * note.level * voice.hit.gain;
                const float wave = level * static_cast<float>(std::sin(kTwoPi * voice.phase[n]));
                voice.phase[n] += (note.from_hz + (note.to_hz - note.from_hz) * along) / static_cast<double>(kSampleRate);
                const float side = (note.from_side + (note.to_side - note.from_side) * along) * voice.hit.side;
                const float to_left = std::min(1.0f, 1.0f - side), to_right = std::min(1.0f, 1.0f + side);
                left += wave * to_left;
                right += wave * to_right;
                left_level += level * to_left;
                right_level += level * to_right;
            }
            if (over)
                voice.hit.feel = Feel::none;
        }
        // Patterns that together ask for more than there is are lowered by their level, not cut off.
        out[2 * i] = static_cast<std::int16_t>(std::lround(left / std::max(1.0f, left_level) * kFullScale));
        out[2 * i + 1] = static_cast<std::int16_t>(std::lround(right / std::max(1.0f, right_level) * kFullScale));
    }
}

FeelMotors FeelVoices::motors(std::int64_t now_ns)
{
    FeelMotors most;
    for (Voice &voice : voices_)
    {
        if (voice.hit.feel == Feel::none)
            continue;
        const float now = static_cast<float>(now_ns - voice.hit.time_ns) / 1e6f;
        bool over = true;
        for (const Pulse &pulse : pattern_of(voice.hit.feel).pulses)
        {
            if (pulse.length <= 0.0f || now >= pulse.at + pulse.length)
                continue;
            over = false;
            if (now < pulse.at)
                continue;
            const auto scaled = [&](std::uint8_t value) { return static_cast<std::uint8_t>(value * voice.hit.gain); };
            std::uint8_t large = scaled(pulse.large), small = scaled(pulse.small);
            most.large = std::max(most.large, large);
            most.small = std::max(most.small, small);
        }
        if (over)
            voice.hit.feel = Feel::none;
    }
    return most;
}

bool FeelVoices::active() const
{
    return std::any_of(voices_.begin(), voices_.end(), [](const Voice &voice) { return voice.hit.feel != Feel::none; });
}

void FeelVoices::clear()
{
    voices_ = {};
}

} // namespace pe::audio
