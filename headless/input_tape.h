// SPDX-License-Identifier: GPL-3.0-or-later
// A recorded stretch of play (input_recording.h): the file, how its scenes are recognised, and how it is
// played back. Nothing here touches the console, a clock or a file: tools/check-input-tape.cpp runs it.
//
// The file: a header, then records. Each record is a type byte, how far its frame and its time (ms) are from
// the record before (zigzag varints) and its own bytes, all little-endian. Frames count the game's frames
// since its session began. What cannot be read ends the tape there: a file cut short plays up to the cut.
//
// Scenes: a load takes another number of frames in every run, so counting frames alone drifts. Wherever the
// picture jumps (a cut, out of black, or a picture that stood still) and settles, the recording keeps a 16x9
// grey picture of the new scene, if nothing since the scene before looked like it. At a replay the input
// recorded after a scene waits until that scene is on the screen, and counts its frames from there. A shorter
// load is met early and jumps ahead, a longer one is waited for.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "ps5_pad.hpp"

namespace Eden::Tape {
inline constexpr char kMagic[8] = {'E', 'D', 'E', 'N', 'T', 'A', 'P', 'E'};
inline constexpr std::uint16_t kVersion = 1;
inline constexpr std::size_t kPlayers = 4;

// ---- the picture -------------------------------------------------------------------------------------
inline constexpr unsigned kGridW = 16, kGridH = 9, kPictureW = kGridW * 4, kPictureH = kGridH * 4;
using Grid = std::array<std::uint8_t, kGridW * kGridH>;

// The grid of a kPictureW x kPictureH BGRA picture. The status line at the top left is left out.
inline Grid MakeGrid(const std::uint8_t* bgra) {
    Grid grid{};
    for (unsigned y = 0; y < kGridH; ++y)
        for (unsigned x = 0; x < kGridW; ++x) {
            if (y == 0 && x < 5) continue;
            unsigned sum = 0;
            for (unsigned i = 0; i < 16; ++i) {
                const std::uint8_t* p = bgra + ((y * 4 + i / 4) * kPictureW + x * 4 + i % 4) * 4;
                sum += (p[0] * 29u + p[1] * 150u + p[2] * 77u) >> 8;
            }
            grid[y * kGridW + x] = static_cast<std::uint8_t>(sum / 16);
        }
    return grid;
}
// The mean difference of two pictures, 0-255. The same scene in two runs: mostly below 5; two scenes: 20 and more.
inline float Distance(const Grid& a, const Grid& b) {
    int sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += std::abs(int{a[i]} - int{b[i]});
    return static_cast<float>(sum) / static_cast<float>(a.size());
}
inline float Mean(const Grid& grid) { return Distance(grid, Grid{}); }
// Bright and varied enough to be told from others (not black, white or one colour).
inline bool Telling(const Grid& grid) {
    const float mean = Mean(grid);
    float spread = 0;
    for (const std::uint8_t v : grid) spread += std::abs(static_cast<float>(v) - mean);
    return mean >= 14.0f && spread / static_cast<float>(grid.size()) >= 6.0f;
}

// Pictures this close are the same moment of a scene; a scene of another run may be this far from the recorded one.
inline constexpr float kPerfect = 1.5f, kSame = 8.0f;

struct Scene {
    std::uint32_t frame = 0, ms = 0;
    Grid grid{}, before{}; // the scene, and the picture it replaced
};

// Finds the moments the picture jumps to another scene and settles there.
class SceneFinder {
public:
    static constexpr std::size_t kBack = 12;     // pictures between the two compared
    static constexpr float kJump = 14.0f, kJumpFromStill = 24.0f, kSettled = 2.0f, kNew = 14.0f;
    static constexpr unsigned kLongest = 40;     // pictures a scene may go on moving before it is taken as it is

    // `fresh`: nothing since the scene before looked like this one (only then can a replay wait for it).
    struct Found { Scene scene; bool fresh; };
    std::optional<Found> Feed(std::uint32_t frame, std::uint32_t ms, const Grid& grid) {
        for (std::size_t i = kBack; i > 0; --i) last[i] = last[i - 1], when[i] = when[i - 1];
        last[0] = grid;
        when[0] = {frame, ms};
        have = std::min(have + 1, kBack + 1);
        const float change = have > 1 ? Distance(grid, last[1]) : 0.0f;
        const bool was_still = still >= 30;
        still = change < 0.8f ? still + 1 : 0;
        since_dark = Mean(grid) < 8.0f ? 0 : since_dark + 1;
        if (!open) {
            if (have <= kBack) return {};
            const float jump = Distance(grid, last[kBack]);
            const bool cut = change > kJump || (have > 2 && Distance(grid, last[2]) > kJump);
            still_before = was_still ? kBack : still_before > 0 ? still_before - 1 : 0;
            if (jump > kJump && (cut || since_dark < 90 || (still_before > 0 && jump > kJumpFromStill))) {
                open = true;
                opened = 0;
                before = last[kBack];
            } else {
                Remember(last[kBack]);
                return {};
            }
        }
        ++opened;
        if (opened < 4 || (Distance(grid, last[3]) >= kSettled && opened < kLongest)) return {};
        open = false;
        have = 1; // (the next jump is measured from here)
        // The scene began with the first picture that already looked like this one: a replay knows it by that one.
        std::size_t first = 0;
        while (first < kBack && first + 1 < opened && Distance(last[first + 1], grid) <= kPerfect) ++first;
        if (!Telling(grid)) return {};
        const bool fresh = std::all_of(history.begin(), history.end(), [&](const Grid& old) { return Distance(old, grid) >= kNew; });
        if (fresh) {
            history.clear();
            history.push_back(grid);
        }
        return Found{{when[first].first, when[first].second, grid, before}, fresh};
    }
    // Whether the picture has stood (nearly) still for half a second at 60 fps.
    bool Still() const { return still >= 30; }

private:
    void Remember(const Grid& grid) {
        if (++skipped < step) return;
        skipped = 0;
        history.push_back(grid);
        if (history.size() < 2000) return;
        for (std::size_t i = 0; i < history.size() / 2; ++i) history[i] = history[i * 2];
        history.resize(history.size() / 2);
        step *= 2;
    }
    std::array<Grid, kBack + 1> last{};
    std::array<std::pair<std::uint32_t, std::uint32_t>, kBack + 1> when{}; // frame, ms
    std::size_t have = 0;
    std::vector<Grid> history;
    Grid before{};
    bool open = false;
    unsigned opened = 0, still = 0, still_before = 0, since_dark = 1000, skipped = 0, step = 6;
};

// ---- the controller ----------------------------------------------------------------------------------
// What a controller sent, as the pad reads it (Pad::Consume). Motion in steps of 1/800 rad/s and 1/2000 G.
struct State {
    std::uint32_t buttons = 0;
    std::array<std::uint8_t, 6> sticks{128, 128, 128, 128, 0, 0}; // left x y, right x y, L2, R2
    std::array<std::int16_t, 6> motion{};                         // turning x y z, acceleration x y z
    std::array<std::uint16_t, 4> touch{};                         // two fingers x y
    std::array<std::uint8_t, 3> fingers{};                        // how many, their ids
    bool operator==(const State&) const = default;
    bool SameKeys(const State& o) const {
        return buttons == o.buttons && sticks == o.sticks && touch == o.touch && fingers == o.fingers;
    }
    // Motion a game could notice: a controller that lies still is not recorded over and over.
    bool Moved(const State& o) const {
        for (std::size_t i = 0; i < 6; ++i)
            if (std::abs(motion[i] - o.motion[i]) > (i < 3 ? 16 : 40)) return true;
        return false;
    }
    // Pressed by a person or another tool: a button, a trigger, or a stick well off its centre.
    bool Pressed() const {
        const auto off = [&](std::size_t i) { return std::abs(int{sticks[i]} - 128) > 50; };
        return buttons != 0 || off(0) || off(1) || off(2) || off(3) || sticks[4] > 60 || sticks[5] > 60;
    }
};
inline std::int16_t Step16(float value, float scale) {
    return static_cast<std::int16_t>(std::clamp(std::isfinite(value) ? value * scale : 0.0f, -32767.0f, 32767.0f));
}
inline State Of(const ps5::pad::Data& d) {
    if (!ps5::pad::is_usable(d)) return {}; // (the system has the controller: nothing is pressed)
    State s;
    s.buttons = d.buttons;
    // The shortcuts of the app itself (Touchpad with L1, R1 or Triangle) are not the game's: a replay must not leave it.
    using namespace ps5::pad;
    if ((s.buttons & kButtonTouchPad) != 0 && (s.buttons & (kButtonL1 | kButtonR1 | kButtonTriangle)) != 0)
        s.buttons &= ~(kButtonTouchPad | kButtonL1 | kButtonR1 | kButtonTriangle);
    s.sticks = {d.left_stick.x, d.left_stick.y, d.right_stick.x, d.right_stick.y, d.triggers.l2, d.triggers.r2};
    for (std::size_t i = 0; i < 4; ++i) // (a stick at rest flickers by a step; the pad's dead zone, 0.08, takes these for the centre anyway)
        if (std::abs(int{s.sticks[i]} - 128) <= 10) s.sticks[i] = 128;
    s.motion = {Step16(d.angular_velocity.x, 800), Step16(d.angular_velocity.y, 800), Step16(d.angular_velocity.z, 800),
                Step16(d.acceleration.x, 2000), Step16(d.acceleration.y, 2000), Step16(d.acceleration.z, 2000)};
    for (std::size_t i = 0; i < 3; ++i) // (a controller at rest: its sensor's noise must not turn the view for minutes)
        if (std::abs(s.motion[i]) <= 16) s.motion[i] = 0;
    const std::uint8_t count = std::min<std::uint8_t>(d.touch.count, 2);
    s.fingers[0] = count;
    for (std::size_t i = 0; i < count; ++i) {
        s.touch[i * 2] = d.touch.points[i].x;
        s.touch[i * 2 + 1] = d.touch.points[i].y;
        s.fingers[i + 1] = d.touch.points[i].id;
    }
    return s;
}
inline ps5::pad::Data ToData(const State& s, std::uint64_t timestamp_us) {
    auto d = ps5::pad::neutral_data(timestamp_us);
    d.connected = 1;
    d.buttons = s.buttons;
    d.left_stick = {s.sticks[0], s.sticks[1]};
    d.right_stick = {s.sticks[2], s.sticks[3]};
    d.triggers.l2 = s.sticks[4];
    d.triggers.r2 = s.sticks[5];
    d.angular_velocity = {s.motion[0] / 800.0f, s.motion[1] / 800.0f, s.motion[2] / 800.0f};
    d.acceleration = {s.motion[3] / 2000.0f, s.motion[4] / 2000.0f, s.motion[5] / 2000.0f};
    d.touch.count = s.fingers[0];
    for (std::size_t i = 0; i < 2; ++i) {
        d.touch.points[i].x = s.touch[i * 2];
        d.touch.points[i].y = s.touch[i * 2 + 1];
        d.touch.points[i].id = s.fingers[i + 1];
    }
    return d;
}
// A move of the second-generation small controller's mouse sensors that did not come from a controller (development_input.h).
struct MouseMove {
    std::uint8_t player = 0, hands = 0, surface = 0;
    std::int32_t dx = 0, dy = 0;
};
struct Event {
    std::uint32_t frame = 0, ms = 0;
    std::uint8_t player = 0;
    bool is_mouse = false;
    State state{};
    MouseMove mouse{};
};

// ---- the file ----------------------------------------------------------------------------------------
struct Header {
    std::uint64_t title = 0;
    std::uint32_t rate_millihertz = 0; // the game's clock when the recording began
    std::string game_version, emulator_version, game_file;
};
enum Type : std::uint8_t { kState = 1, kMouse = 2, kScene = 3, kClock = 4, kEnd = 5 };

class Writer {
public:
    std::vector<std::uint8_t> bytes; // taken by the caller whenever it likes

    void Begin(const Header& header) {
        bytes.insert(bytes.end(), std::begin(kMagic), std::end(kMagic));
        Fixed(kVersion, 2);
        Fixed(header.title, 8);
        Fixed(header.rate_millihertz, 4);
        for (const std::string* text : {&header.game_version, &header.emulator_version, &header.game_file}) {
            const std::size_t size = std::min<std::size_t>(text->size(), 255);
            bytes.push_back(static_cast<std::uint8_t>(size));
            bytes.insert(bytes.end(), text->begin(), text->begin() + static_cast<std::ptrdiff_t>(size));
        }
    }
    void Add(std::uint32_t frame, std::uint32_t ms, std::uint8_t player, const State& now) {
        const State& old = states[player % kPlayers];
        const std::uint8_t changed = static_cast<std::uint8_t>((now.buttons != old.buttons) | (now.sticks != old.sticks) << 1 |
                                                               (now.motion != old.motion) << 2 |
                                                               (now.touch != old.touch || now.fingers != old.fingers) << 3);
        Start(kState, frame, ms);
        bytes.push_back(static_cast<std::uint8_t>(player % kPlayers << 4 | changed));
        if (changed & 1) Fixed(now.buttons, 4);
        if (changed & 2) bytes.insert(bytes.end(), now.sticks.begin(), now.sticks.end());
        if (changed & 4) for (const std::int16_t v : now.motion) Fixed(static_cast<std::uint16_t>(v), 2);
        if (changed & 8) {
            for (const std::uint16_t v : now.touch) Fixed(v, 2);
            bytes.insert(bytes.end(), now.fingers.begin(), now.fingers.end());
        }
        states[player % kPlayers] = now;
    }
    void Add(std::uint32_t frame, std::uint32_t ms, const MouseMove& move) {
        Start(kMouse, frame, ms);
        bytes.push_back(static_cast<std::uint8_t>(move.player << 4 | (move.surface != 0) << 2 | (move.hands & 3)));
        Signed(move.dx);
        Signed(move.dy);
    }
    void Add(const Scene& scene) {
        Start(kScene, scene.frame, scene.ms);
        bytes.insert(bytes.end(), scene.grid.begin(), scene.grid.end());
        bytes.insert(bytes.end(), scene.before.begin(), scene.before.end());
    }
    void Clock(std::uint32_t frame, std::uint32_t ms) { Start(kClock, frame, ms); }
    void End(std::uint32_t frame, std::uint32_t ms) { Start(kEnd, frame, ms); }

private:
    void Start(Type type, std::uint32_t frame, std::uint32_t ms) {
        bytes.push_back(type);
        Signed(static_cast<std::int64_t>(frame) - last_frame);
        Signed(static_cast<std::int64_t>(ms) - last_ms);
        last_frame = frame;
        last_ms = ms;
    }
    void Fixed(std::uint64_t value, int size) {
        for (int i = 0; i < size; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    }
    void Signed(std::int64_t value) {
        std::uint64_t v = static_cast<std::uint64_t>(value) << 1 ^ static_cast<std::uint64_t>(value >> 63);
        for (; v >= 0x80; v >>= 7) bytes.push_back(static_cast<std::uint8_t>(v | 0x80));
        bytes.push_back(static_cast<std::uint8_t>(v));
    }
    std::array<State, kPlayers> states{};
    std::int64_t last_frame = 0, last_ms = 0;
};

struct Recording {
    Header header;
    std::vector<Event> events;
    std::vector<Scene> scenes;
    std::uint32_t frames = 0, ms = 0;
    bool complete = false; // it has its end record
    std::string error;     // why it cannot be played at all
};

class Reader {
public:
    static Recording Read(std::span<const std::uint8_t> file) {
        Reader in{file};
        Recording tape;
        char magic[8]{};
        for (char& c : magic) c = static_cast<char>(in.Byte());
        if (!in.good || std::memcmp(magic, kMagic, sizeof magic) != 0) return Bad(tape, "not a recording");
        if (const auto version = in.Fixed(2); version != kVersion)
            return Bad(tape, "written by another version of the recorder (" + std::to_string(version) + ")");
        tape.header.title = in.Fixed(8);
        tape.header.rate_millihertz = static_cast<std::uint32_t>(in.Fixed(4));
        for (std::string* text : {&tape.header.game_version, &tape.header.emulator_version, &tape.header.game_file})
            for (std::size_t size = in.Byte(); size > 0 && in.good; --size) text->push_back(static_cast<char>(in.Byte()));
        if (!in.good) return Bad(tape, "the header is cut short");
        while (in.good && in.at < file.size() && in.Record(tape)) {}
        const auto earlier = [](const auto& a, const auto& b) { return a.frame < b.frame; };
        std::stable_sort(tape.events.begin(), tape.events.end(), earlier);
        std::stable_sort(tape.scenes.begin(), tape.scenes.end(), earlier);
        return tape;
    }

private:
    explicit Reader(std::span<const std::uint8_t> file) : data{file} {}
    static Recording& Bad(Recording& tape, std::string why) {
        tape.error = std::move(why);
        return tape;
    }
    // One record; false at the end of the tape, at a cut or at bytes that are none.
    bool Record(Recording& tape) {
        const auto type = Byte();
        frame += Signed();
        ms += Signed();
        if (!good || type < kState || type > kEnd || frame < 0 || ms < 0 || frame > INT32_MAX || ms > INT32_MAX) return false;
        const auto f = static_cast<std::uint32_t>(frame), t = static_cast<std::uint32_t>(ms);
        if (type == kState) {
            const unsigned head = Byte();
            State s = states[head >> 4 & 3];
            if (head & 1) s.buttons = static_cast<std::uint32_t>(Fixed(4));
            if (head & 2) for (auto& v : s.sticks) v = Byte();
            if (head & 4) for (auto& v : s.motion) v = static_cast<std::int16_t>(Fixed(2));
            if (head & 8) {
                for (auto& v : s.touch) v = static_cast<std::uint16_t>(Fixed(2));
                for (auto& v : s.fingers) v = Byte();
            }
            if (!good || head >> 6 != 0) return false;
            states[head >> 4 & 3] = s;
            tape.events.push_back({f, t, static_cast<std::uint8_t>(head >> 4), false, s, {}});
        } else if (type == kMouse) {
            const unsigned head = Byte();
            const auto dx = static_cast<std::int32_t>(Signed()), dy = static_cast<std::int32_t>(Signed());
            if (!good) return false;
            const auto player = static_cast<std::uint8_t>(head >> 4 & 3);
            tape.events.push_back({f, t, player, true, {},
                                   {player, static_cast<std::uint8_t>(head & 3), static_cast<std::uint8_t>(head >> 2 & 1), dx, dy}});
        } else if (type == kScene) {
            Scene scene{f, t, {}, {}};
            for (auto& v : scene.grid) v = Byte();
            for (auto& v : scene.before) v = Byte();
            if (!good) return false;
            tape.scenes.push_back(scene);
        }
        tape.frames = std::max(tape.frames, f);
        tape.ms = std::max(tape.ms, t);
        tape.complete = type == kEnd;
        return type != kEnd;
    }
    std::uint8_t Byte() {
        if (at >= data.size()) return good = false, std::uint8_t{0};
        return data[at++];
    }
    std::uint64_t Fixed(int size) {
        std::uint64_t value = 0;
        for (int i = 0; i < size; ++i) value |= std::uint64_t{Byte()} << (8 * i);
        return value;
    }
    std::int64_t Signed() {
        std::uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const std::uint8_t b = Byte();
            v |= std::uint64_t{b & 0x7Fu} << shift;
            if (b < 0x80) return static_cast<std::int64_t>(v >> 1) ^ -static_cast<std::int64_t>(v & 1);
        }
        good = false;
        return 0;
    }
    std::span<const std::uint8_t> data;
    std::size_t at = 0;
    bool good = true;
    std::int64_t frame = 0, ms = 0;
    std::array<State, kPlayers> states{};
};
} // namespace Eden::Tape
