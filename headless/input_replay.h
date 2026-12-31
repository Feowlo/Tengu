// SPDX-License-Identifier: GPL-3.0-or-later
// Plays a recording (input_tape.h) back: what is due at a frame, and the waiting for its scenes.
//
// The recording's own frame count is "position". It follows the game's frames and stops at the next recorded
// scene until that scene is seen; the scene's frame then sets how the two counts relate. While it waits, the
// last input stays for a second, then nothing is pressed. When the scene does not come:
//   - another scene came instead (a loading picture chosen at random): taken for it after 3 s;
//   - the picture before the scene still stands (a longer load): up to 90 s, then the replay stops;
//   - a picture that stands still but is another: 20 s; one that moves: 10 s (each halved after a miss
//     before it); then the replay goes on without it.
// Three scenes missed one after another: the game went another way (random numbers, a clock, opponents), and
// the replay stops. A missed scene that is seen after all within 30 s puts the replay back to it.
#pragma once
#include "input_tape.h"

namespace Eden::Tape {
class Replay {
public:
    enum class Phase : std::uint8_t { playing, waiting, done, lost };
    static constexpr std::uint64_t kLoadMs = 90'000, kStillMs = 20'000, kMovingMs = 10'000, kOtherSceneMs = 3'000,
                                   kLateMs = 30'000, kNoPictureMs = 20'000, kKeepInputMs = 1'000;
    static constexpr int kMissedInARow = 3;
    // Nobody answers a scene within this many frames of it, and a picture reaches us a few frames after its own:
    // input this close behind a scene (what brought it, or a stick being moved anyway) does not wait for it.
    static constexpr int kBefore = 8;

    explicit Replay(Recording recording) : tape{std::move(recording)} {}

    // A picture of the game, with the frame it is of. In order.
    void Picture(std::uint32_t frame, std::uint64_t ms, const Grid& grid) {
        if (Over()) return;
        last_picture_ms = ms;
        picture = grid;
        if (const auto found = finder.Feed(frame, 0, grid)) {
            other_frame = found->scene.frame;
            other_ms = ms;
            other = true;
        }
        if (late >= 0 && Since(ms, late_since) > kLateMs) late = -1;
        if (candidate >= 0) {
            Refine(frame, ms);
        } else if (next < tape.scenes.size() && Distance(grid, tape.scenes[next].grid) <= kSame) {
            Take(static_cast<int>(next), frame);
        } else if (late >= 0 && Distance(grid, tape.scenes[static_cast<std::size_t>(late)].grid) <= kSame * 0.6f) {
            Take(late, frame);
        } else if (wait_since != 0 && next + 1 < tape.scenes.size() && Distance(grid, tape.scenes[next + 1].grid) <= kSame * 0.6f) {
            Take(static_cast<int>(next) + 1, frame); // (the game went on by itself)
        }
        if (candidate >= 0 && candidate_distance <= kPerfect) Hit(ms);
    }

    // The input of this moment; call it every few milliseconds. mouse(move) gets each due move once.
    template <class Mouse>
    void Tick(std::uint32_t frame, std::uint64_t ms, Mouse&& mouse) {
        if (Over()) return;
        if (last_picture_ms == 0) last_picture_ms = ms;
        position = static_cast<std::int64_t>(frame) - offset;
        if (next < tape.scenes.size() && position > std::int64_t{tape.scenes[next].frame} + kBefore) {
            if (wait_since == 0) {
                wait_since = std::max<std::uint64_t>(ms, 1);
                wait_frame = frame;
            }
            position = std::int64_t{tape.scenes[next].frame} + kBefore;
            WaitedFor(frame, ms);
        } else {
            wait_since = 0;
        }
        if (phase != Phase::lost) phase = wait_since != 0 ? Phase::waiting : Phase::playing;
        Deliver(ms, mouse);
        // (what comes after the last input needs no replay, unless something was still held)
        const bool held = std::any_of(states.begin(), states.end(), [](const State& s) { return s.Pressed(); });
        if (at == tape.events.size() && (!held || position >= tape.frames)) End(Phase::done, "played to its end");
        quiet = Over() || (wait_since != 0 && Since(ms, wait_since) > kKeepInputMs);
        furthest = std::max(furthest, position);
    }
    State Now(std::size_t player) const { return quiet ? State{} : states[player % kPlayers]; }
    bool Uses(std::size_t player) const {
        return std::any_of(tape.events.begin(), tape.events.end(), [&](const Event& e) { return e.player == player; });
    }
    void Stop(std::string why) { End(Phase::lost, std::move(why)); }
    bool Over() const { return phase == Phase::done || phase == Phase::lost; }

    // For the reports.
    const Recording& Tape() const { return tape; }
    Phase phase = Phase::playing;
    std::string reason;
    int hits = 0, missed = 0;
    float distance_sum = 0;       // of the hits: how well the scenes matched
    std::int64_t furthest = 0;    // the furthest recorded frame played
    std::int64_t offset = 0;      // this run's frame minus the recording's
    std::uint64_t waited_ms = 0;  // in all, before scenes
    std::size_t Next() const { return next; }

private:
    // (pictures and input come from two threads, whose clocks were read at slightly different moments)
    static std::uint64_t Since(std::uint64_t now, std::uint64_t then) { return now > then ? now - then : 0; }
    void End(Phase to, std::string why) {
        if (Over()) return;
        phase = to;
        reason = std::move(why);
        quiet = true;
    }
    void Take(int scene, std::uint32_t frame) {
        candidate = scene;
        candidate_frame = frame;
        candidate_distance = Distance(picture, tape.scenes[static_cast<std::size_t>(scene)].grid);
        worse = 0;
    }
    // A scene fades in: the frame that looks most like the recorded one is it.
    void Refine(std::uint32_t frame, std::uint64_t ms) {
        const float d = Distance(picture, tape.scenes[static_cast<std::size_t>(candidate)].grid);
        if (d < candidate_distance - 0.3f) {
            candidate_distance = d;
            candidate_frame = frame;
            worse = 0;
        } else if (++worse >= 4) {
            Hit(ms);
        }
    }
    void Hit(std::uint64_t ms) {
        const auto scene = static_cast<std::size_t>(candidate);
        const Scene& seen = tape.scenes[scene];
        const std::int64_t now = std::int64_t{candidate_frame} - seen.frame;
        const bool back = candidate == late;
        // A frame or two is how exactly a picture can be placed: the count so far is the better one then.
        if (back || std::abs(now - offset) > 2) offset = now;
        missed += back ? -1 : static_cast<int>(scene - next);
        ++hits;
        in_a_row = 0;
        distance_sum += candidate_distance;
        if (wait_since != 0) waited_ms += Since(ms, wait_since);
        next = scene + 1;
        candidate = late = -1;
        other = false;
        wait_since = 0;
        // Input recorded before the scene is behind it now (or, after a scene seen late, still to come).
        const std::size_t given = back ? 0 : at;
        states = {};
        for (at = 0; at < tape.events.size() && (at < given || tape.events[at].frame <= seen.frame); ++at)
            if (!tape.events[at].is_mouse) states[tape.events[at].player] = tape.events[at].state;
        delivered = false;
    }
    void WaitedFor(std::uint32_t frame, std::uint64_t ms) {
        if (candidate >= 0) return;
        const std::uint64_t waited = Since(ms, wait_since);
        if (Since(ms, last_picture_ms) > kNoPictureMs) return End(Phase::lost, "no pictures of the game to find its scenes in");
        // (only a scene that came about when this one was due)
        if (other && std::int64_t{other_frame} + 60 >= wait_frame && Since(ms, other_ms) > kOtherSceneMs && waited > kOtherSceneMs)
            return Miss(other_frame, ms);
        if (Distance(picture, tape.scenes[next].before) <= kSame) {
            if (waited > kLoadMs) End(Phase::lost, "the next scene did not come in 90 s");
        } else if (waited > (finder.Still() ? kStillMs : kMovingMs) >> in_a_row) {
            Miss(frame, ms);
        }
    }
    void Miss(std::uint32_t frame, std::uint64_t ms) {
        offset = std::int64_t{frame} - tape.scenes[next].frame;
        late = static_cast<int>(next);
        late_since = ms;
        waited_ms += Since(ms, wait_since);
        ++next;
        ++missed;
        wait_since = 0;
        other = false;
        if (++in_a_row >= kMissedInARow) End(Phase::lost, "3 scenes in a row were not the recorded ones");
    }
    template <class Mouse>
    void Deliver(std::uint64_t ms, Mouse&& mouse) {
        std::array<bool, kPlayers> changed{};
        for (; at < tape.events.size() && tape.events[at].frame <= position; ++at) {
            const Event& event = tape.events[at];
            // States recorded within one frame (a load shows no new ones) keep their distance in time; and a
            // state is given out for one call at least, so that a short press is never swallowed.
            if (delivered && event.frame == last_frame && Since(ms, last_ms) < std::min<std::uint64_t>(event.ms - last_event_ms, 100)) return;
            if (event.is_mouse) {
                mouse(event.mouse);
            } else {
                if (changed[event.player]) return;
                changed[event.player] = true;
                states[event.player] = event.state;
            }
            delivered = true;
            last_frame = event.frame;
            last_event_ms = event.ms;
            last_ms = ms;
        }
    }

    const Recording tape;
    SceneFinder finder;
    Grid picture{};
    std::array<State, kPlayers> states{};
    std::int64_t position = 0;
    std::size_t next = 0, at = 0;
    std::uint64_t wait_since = 0, last_picture_ms = 0, last_ms = 0, late_since = 0, other_ms = 0;
    std::uint32_t last_frame = 0, last_event_ms = 0, candidate_frame = 0, other_frame = 0, wait_frame = 0;
    float candidate_distance = 0;
    int candidate = -1, late = -1, worse = 0, in_a_row = 0;
    bool other = false, delivered = false, quiet = false;
};
} // namespace Eden::Tape
