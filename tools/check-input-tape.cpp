// SPDX-License-Identifier: GPL-3.0-or-later
// Input recordings (headless/input_tape.h, input_replay.h) against a pretend game: the file, a replay that
// gives the game the same input at the same moments, loads that take longer or shorter, scenes that differ,
// a game that goes its own way, and files cut short. tools/check-input-tape.sh builds and runs it.
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <random>
#include "headless/input_replay.h"

using namespace Eden::Tape;
namespace {
int failures = 0, checks = 0;
void Check(bool ok, const std::string& what) {
    ++checks;
    if (ok) return;
    ++failures;
    std::printf("FAIL %s\n", what.c_str());
}
constexpr std::uint32_t kA = ps5::pad::kButtonCross, kDown = ps5::pad::kButtonDown;

Grid Art(unsigned seed, unsigned light = 200) {
    std::mt19937 random{seed};
    Grid grid{};
    for (auto& v : grid) v = static_cast<std::uint8_t>(random() % light);
    return grid;
}
// Boot (black), title, load, menu (three entries), load, field. Every step is by its own frame number.
struct Game {
    struct Way {
        int boot = 200, load1 = 90, load2 = 300;
        unsigned loading_art = 0;    // 0: black loads; else a loading picture
        bool own_way = false;        // the field's cuts are at random moments and to random places
        unsigned noise = 0;          // the pictures differ a little from run to run
    };
    explicit Game(Way way_, unsigned seed) : way{way_}, number{seed}, random{seed} {}
    enum Place { boot, title, load1, menu, load2, field };
    Place place = boot;
    int t = 0, cursor = 0, chosen = -1, cut = 0;
    double x = 0;
    std::uint32_t held = 0;
    std::vector<std::string> log; // what the game made of its input, each with the frame since its place began
    Way way;
    unsigned number;
    std::mt19937 random;

    void Go(Place to) { place = to, t = 0; }
    Grid Frame(const State& in) {
        const std::uint32_t pressed = in.buttons & ~held;
        held = in.buttons;
        ++t;
        const auto note = [&](const char* what) { log.push_back(std::to_string(place) + ":" + what + "@" + std::to_string(t)); };
        switch (place) {
        case boot: if (t >= way.boot) Go(title); break;
        case title: if (pressed & kA) note("a"), Go(load1); break;
        case load1: if (t >= way.load1) Go(menu); break;
        case menu:
            if (pressed & kDown) note("down"), cursor = (cursor + 1) % 3;
            if (pressed & kA) note("a"), chosen = cursor, Go(load2);
            break;
        case load2: if (t >= way.load2) Go(field); break;
        case field:
            x += (in.sticks[0] - 128) / 127.0;
            if (pressed & kA) note("jump");
            if (way.own_way ? random() % 200 == 0 : t % 900 == 0) ++cut;
            break;
        }
        return Show();
    }
    Grid Show() {
        Grid grid{};
        if (place == title) grid = Art(1);
        if ((place == load1 || place == load2) && way.loading_art != 0) grid = Art(way.loading_art + place);
        if (place == menu) {
            grid = Art(2);
            for (unsigned i = 0; i < 6; ++i) grid[40u + static_cast<unsigned>(cursor) * 16u + i] = 250;
        }
        if (place == field) {
            const unsigned where = way.own_way ? 1000u + number * 5000u + static_cast<unsigned>(cut) * 77u : 100u + static_cast<unsigned>(cut);
            grid = Art(where);
            const int shift = static_cast<int>(x / 60.0);
            for (unsigned i = 0; i < 16; ++i) grid[128 + i] = static_cast<std::uint8_t>((static_cast<int>(i) * 16 + shift * 4) & 255);
        }
        if (way.noise != 0 && Mean(grid) > 0)
            for (auto& v : grid) v = static_cast<std::uint8_t>(std::min(255, v + static_cast<int>(random() % 5)));
        return grid;
    }
};
// What somebody plays: by what is on the screen, as a person does.
struct Script {
    std::map<std::pair<int, int>, State> at; // (place, frame since it began) -> what is held from then on
};
State Press(std::uint32_t buttons) { State s; s.buttons = buttons; return s; }
State Stick(std::uint8_t x) { State s; s.sticks[0] = x; return s; }
Script Usual() {
    Script s;
    s.at[{Game::title, 120}] = Press(kA);
    s.at[{Game::title, 126}] = {};
    s.at[{Game::load1, 5}] = {};
    s.at[{Game::menu, 60}] = Press(kDown);
    s.at[{Game::menu, 64}] = {};
    s.at[{Game::menu, 100}] = Press(kA);
    s.at[{Game::load2, 6}] = {};
    for (int i = 0; i < 12; ++i) {
        s.at[{Game::field, 100 + i * 200}] = Stick(i % 2 ? 10 : 250);
        s.at[{Game::field, 180 + i * 200}] = Press(kA);
        s.at[{Game::field, 184 + i * 200}] = {};
    }
    return s;
}
struct Played { Game game; std::vector<std::uint8_t> file; std::vector<Event> given; };

Played Record(Game::Way way, unsigned seed, int frames, const std::vector<int>& mash = {}) {
    Played p{Game{way, seed}, {}, {}};
    Writer writer;
    writer.Begin({0x0100AAAAAAAAA000ULL, 60000, "1.2.0", "1.0", "Game \"x\".nsp"});
    SceneFinder finder;
    const Script script = Usual();
    State now{};
    for (int f = 0; f < frames; ++f) {
        State next = now;
        if (const auto it = script.at.find({p.game.place, p.game.t}); it != script.at.end()) next = it->second;
        for (const int m : mash) {
            if (p.game.place != Game::load2) break;
            if (p.game.t == m) next = Press(kA);
            if (p.game.t == m + 3) next = {};
        }
        const auto frame = static_cast<std::uint32_t>(f), ms = frame * 50 / 3;
        if (!(next == now)) {
            writer.Add(frame, ms, 0, next);
            p.given.push_back({frame, ms, 0, false, next, {}});
            now = next;
        }
        const Grid grid = p.game.Frame(now);
        if (const auto found = finder.Feed(frame, ms, grid); found && found->fresh) writer.Add(found->scene);
    }
    writer.End(static_cast<std::uint32_t>(frames), static_cast<std::uint32_t>(frames) * 50 / 3);
    p.file = writer.bytes;
    return p;
}
std::string Text(const std::vector<std::string>& log) {
    std::string all;
    for (const auto& line : log) all += " " + line;
    return all;
}
struct Result { Game game; Replay replay; int frames; };
Result Play(const std::vector<std::uint8_t>& file, Game::Way way, unsigned seed, int frames, int lag = 3) {
    Result r{Game{way, seed}, Replay{Reader::Read(file)}, 0};
    std::vector<Grid> shown;
    const auto nothing = [](const MouseMove&) {};
    for (int f = 0; f < frames && !r.replay.Over(); ++f, ++r.frames) {
        const auto frame = static_cast<std::uint32_t>(f);
        const std::uint64_t ms = 1000 + frame * 50 / 3;
        for (int poll = 0; poll < 4; ++poll) r.replay.Tick(frame, ms + static_cast<unsigned>(poll) * 4, nothing);
        shown.push_back(r.game.Frame(r.replay.Now(0)));
        if (f >= lag) r.replay.Picture(frame - static_cast<unsigned>(lag), ms, shown[static_cast<std::size_t>(f - lag)]);
    }
    return r;
}
std::string Said(const Result& r) {
    return " (" + r.replay.reason + ", hit " + std::to_string(r.replay.hits) + " missed " + std::to_string(r.replay.missed) + " of " +
           std::to_string(r.replay.Tape().scenes.size()) + ", frame " + std::to_string(r.replay.furthest) + " of " + std::to_string(r.replay.Tape().frames) +
           ", chosen " + std::to_string(r.game.chosen) + ")";
}
// The same presses at the same places, each at most `slack` frames from where it was.
bool Same(const std::vector<std::string>& a, const std::vector<std::string>& b, int slack) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto x = a[i].find('@'), y = b[i].find('@');
        if (a[i].substr(0, x) != b[i].substr(0, y) || std::abs(std::atoi(a[i].c_str() + x + 1) - std::atoi(b[i].c_str() + y + 1)) > slack) return false;
    }
    return true;
}
void FileChecks() {
    std::mt19937 random{5};
    Writer writer;
    const Header header{0x0100F2C0115B6000ULL, 30000, "1.4.2", "1.23", std::string(300, 'n')};
    writer.Begin(header);
    std::vector<Event> given;
    std::vector<Scene> scenes;
    std::uint32_t frame = 0, ms = 0;
    for (int i = 0; i < 3000; ++i) {
        frame += random() % 3, ms += random() % 40;
        if (i % 50 == 7) {
            scenes.push_back({frame, ms, Art(random()), Art(random())});
            writer.Add(scenes.back());
        } else if (i % 50 == 8) {
            const MouseMove move{static_cast<std::uint8_t>(random() % 4), 3, static_cast<std::uint8_t>(random() % 2), static_cast<int>(random() % 40000) - 20000, -5};
            given.push_back({frame, ms, move.player, true, {}, move});
            writer.Add(frame, ms, move);
        } else {
            State s;
            s.buttons = random() & 0x1FFFFF;
            for (auto& v : s.sticks) v = static_cast<std::uint8_t>(random());
            if (i % 3 == 0) for (auto& v : s.motion) v = static_cast<std::int16_t>(random());
            if (i % 7 == 0) for (auto& v : s.touch) v = static_cast<std::uint16_t>(random());
            const auto player = static_cast<std::uint8_t>(random() % 4);
            given.push_back({frame, ms, player, false, s, {}});
            writer.Add(frame, ms, player, s);
        }
    }
    writer.End(frame + 10, ms + 100);
    const auto same = [&](const Recording& tape, std::size_t events) {
        for (std::size_t i = 0; i < events; ++i) {
            const Event &a = given[i], &b = tape.events[i];
            if (a.frame != b.frame || a.ms != b.ms || a.player != b.player || a.is_mouse != b.is_mouse || !(a.state == b.state) ||
                a.mouse.dx != b.mouse.dx || a.mouse.dy != b.mouse.dy || a.mouse.surface != b.mouse.surface || a.mouse.hands != b.mouse.hands) return false;
        }
        return true;
    };
    const Recording tape = Reader::Read(writer.bytes);
    Check(tape.error.empty() && tape.complete && tape.header.title == header.title && tape.header.rate_millihertz == 30000 &&
              tape.header.game_version == "1.4.2" && tape.header.emulator_version == "1.23" && tape.header.game_file.size() == 255, "the header comes back");
    Check(tape.events.size() == given.size() && same(tape, given.size()) && tape.frames == frame + 10 && tape.ms == ms + 100, "every input comes back");
    Check(tape.scenes.size() == scenes.size() && std::equal(scenes.begin(), scenes.end(), tape.scenes.begin(), [](const Scene& a, const Scene& b) {
              return a.frame == b.frame && a.ms == b.ms && a.grid == b.grid && a.before == b.before; }), "every scene comes back");
    // Cut anywhere: what was whole before the cut, and nothing else.
    std::size_t last = 0;
    bool grows = true, right = true, never_complete = true;
    for (std::size_t size = 0; size < writer.bytes.size(); size += size < 3000 ? 1 : 37) {
        const Recording cut = Reader::Read({writer.bytes.data(), size});
        grows = grows && cut.events.size() >= last && cut.events.size() <= given.size();
        right = right && same(cut, std::min(cut.events.size(), given.size()));
        never_complete = never_complete && !cut.complete;
        last = cut.events.size();
    }
    Check(grows && right && last + 40 > given.size(), "a file cut short gives what is whole in it");
    Check(never_complete, "... and is known to be cut");
    Check(!Reader::Read({}).error.empty() && !Reader::Read({writer.bytes.data(), 9}).error.empty(), "an empty file and half a header are refused");
    auto other = writer.bytes;
    other[8] = 9;
    Check(!Reader::Read(other).error.empty(), "another version of the file is refused");
    for (int i = 0; i < 3000; ++i) { // broken bytes: no crash (the sanitizers watch)
        auto broken = writer.bytes;
        broken.resize(4000);
        for (int k = 0; k < 4; ++k) broken[random() % broken.size()] = static_cast<std::uint8_t>(random());
        (void)Reader::Read(broken);
    }
    ps5::pad::Data d = ps5::pad::neutral_data();
    d.connected = 1;
    d.buttons = ps5::pad::kButtonTouchPad | ps5::pad::kButtonL1 | kA;
    d.acceleration = {0.0f, 1.0f, -0.5f};
    d.angular_velocity = {3.5f, 0.01f, -20.0f};
    const State s = Of(d);
    const auto back = ToData(s, 5);
    Check(s.buttons == kA, "the shortcut that leaves the game is not recorded");
    Check(std::abs(back.acceleration.y - 1.0f) < 0.001f && std::abs(back.angular_velocity.z + 20.0f) < 0.002f && back.angular_velocity.y == 0.0f &&
              back.connected == 1 && back.timestamp_us == 5, "motion comes back, a resting sensor's noise does not");
    d.left_stick = {131, 118};
    d.right_stick = {139, 0};
    Check(Of(d).sticks == std::array<std::uint8_t, 6>{128, 128, 139, 0, 0, 0}, "a stick at rest is at its centre, a moved one as it was");
    d.buttons |= ps5::pad::kButtonIntercepted;
    Check(Of(d) == State{}, "nothing is pressed while the system has the controller");
}
void ReplayChecks() {
    const Game::Way usual{};
    const Played kept = Record(usual, 1, 4000);
    const Recording tape = Reader::Read(kept.file);
    Check(kept.game.chosen == 1 && kept.game.log.size() >= 14, "the recording run got to the field by the second entry");
    Check(tape.scenes.size() >= 5, "its scenes were found: " + std::to_string(tape.scenes.size()));
    {
        auto r = Play(kept.file, usual, 1, 6000);
        Check(r.replay.phase == Replay::Phase::done && r.replay.missed == 0 && Same(kept.game.log, r.game.log, 0), "the same loads: the same input at the same frames" + Said(r));
        Check(std::abs(r.game.x - kept.game.x) < 0.01, "... and it ends at the same place: " + std::to_string(r.game.x) + " " + std::to_string(kept.game.x));
    }
    const auto with = [&](const char* what, auto change, int slack) {
        Game::Way way = usual;
        change(way);
        auto r = Play(kept.file, way, 2, 12000);
        Check(r.replay.phase == Replay::Phase::done && r.replay.missed == 0 && Same(kept.game.log, r.game.log, slack), what + Said(r));
        Check(std::abs(r.game.x - kept.game.x) <= 2.0 * slack * 12, std::string{what} + ": the walk ends (nearly) at the same place");
    };
    with("a longer boot", [](auto& w) { w.boot = 900; }, 1);
    with("a shorter boot", [](auto& w) { w.boot = 40; }, 1);
    with("a load of 50 s more", [](auto& w) { w.load2 = 3300; }, 1);
    with("shorter loads", [](auto& w) { w.load1 = 20; w.load2 = 15; }, 1);
    with("every load another length", [](auto& w) { w.boot = 333; w.load1 = 700; w.load2 = 77; }, 1);
    with("pictures that differ a little", [](auto& w) { w.noise = 3; w.load2 = 500; }, 2);
    {   // Presses during the load are for nothing in both runs; none may end up in the field.
        const Played masher = Record(usual, 1, 4000, {50, 100, 150, 200, 250});
        Game::Way way = usual;
        way.load2 = 30;
        auto r = Play(masher.file, way, 1, 6000);
        Check(r.replay.phase == Replay::Phase::done && Same(masher.game.log, r.game.log, 1), "presses made during a load that is shorter now" + Said(r));
    }
    {   // A loading picture chosen at random.
        Game::Way first = usual, second = usual;
        first.loading_art = 50, second.loading_art = 60, second.load1 = 400, second.load2 = 1500;
        const Played art = Record(first, 1, 4000);
        auto r = Play(art.file, second, 1, 12000);
        Check(r.replay.phase == Replay::Phase::done && r.replay.missed > 0 && r.game.chosen == 1 && Same(art.game.log, r.game.log, 2), "other loading pictures" + Said(r) + Text(art.game.log) + " |" + Text(r.game.log));
    }
    {   // The game goes its own way in the field.
        Game::Way own = usual;
        own.own_way = true;
        const Played random = Record(own, 3, 6000);
        auto r = Play(random.file, own, 8, 60000);
        Check(r.replay.phase == Replay::Phase::lost && r.game.place == Game::field && r.game.chosen == 1, "random numbers: through the menus, then it stops" + Said(r));
        Check(r.replay.Now(0) == State{}, "... with nothing pressed");
    }
    {   // The load never ends.
        Game::Way way = usual;
        way.load2 = 1 << 30;
        auto r = Play(kept.file, way, 1, 60000);
        Check(r.replay.phase == Replay::Phase::lost && r.frames < 9000, "a load that never ends: stopped after 90 s" + Said(r));
    }
    {   // No pictures (an HDR frame, a renderer that has none): by the frame count when it has no scenes, else it stops.
        Replay none{Reader::Read(kept.file)};
        for (std::uint32_t f = 0; f < 6000 && !none.Over(); ++f) none.Tick(f, 1000 + f * 16, [](const MouseMove&) {});
        Check(none.phase == Replay::Phase::lost && none.reason.find("no pictures") != std::string::npos, "no pictures: it stops and says so");
    }
    {   // Cut in the field: plays up to the cut.
        auto r = Play({kept.file.begin(), kept.file.begin() + static_cast<std::ptrdiff_t>(kept.file.size() * 9 / 10)}, usual, 1, 6000);
        Check(r.replay.phase == Replay::Phase::done && !r.replay.Tape().complete && r.game.chosen == 1, "a recording cut short plays up to the cut" + Said(r));
    }
    {   // Two presses within one frame (the game showed no new one for a while) both arrive, in order.
        Writer writer;
        writer.Begin({});
        writer.Add(10, 100, 0, Press(kA));
        writer.Add(10, 160, 0, {});
        writer.Add(10, 400, 0, Press(kDown));
        writer.Add(10, 460, 0, {});
        writer.End(20, 500);
        Replay replay{Reader::Read(writer.bytes)};
        std::vector<std::pair<std::uint32_t, std::uint64_t>> seen;
        for (std::uint64_t ms = 1000; ms < 3000 && !replay.Over(); ms += 4) {
            replay.Tick(15, ms, [](const MouseMove&) {});
            const auto b = replay.Now(0).buttons;
            if (seen.empty() || seen.back().first != b) seen.push_back({b, ms});
        }
        Check(seen.size() == 4 && seen[0].first == kA && seen[1].first == 0 && seen[1].second - seen[0].second >= 56 && seen[2].first == kDown, "presses while no frame came keep their length");
    }
}
} // namespace
int main() {
    FileChecks();
    ReplayChecks();
    std::printf("Input tape: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
