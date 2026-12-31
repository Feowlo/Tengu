// SPDX-License-Identifier: GPL-3.0-or-later
// Checks the menu's rumble: its patterns (eglantineps5/pe/audio/cue_feel.hpp), which cue asks for
// which, and the port it plays them through (pe/platform/menu_rumble.hpp) with the pad's own
// opening and closing (radio_input.c), up to a game taking both over and back. The console's calls
// are this file's. With a folder as argument the patterns are also written there as WAV files.
#include "eglantineps5/radio_input.h"
#include "pad_haptics.h"
#include "audio_out_init.h"
#include "pe/audio/cue_feel.hpp"
#include "pe/platform/menu_rumble.hpp"
#include "ps5_pad.hpp"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#define CHECK(x) \
    do { \
        if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } \
    } while (0)

using namespace pe::audio;
using namespace std::chrono_literals;

// ---- the console ----
namespace {
struct Console {
    std::mutex mutex;
    std::vector<std::string> calls;  // what happened to the pad and the port, in order
    std::vector<std::int16_t> pcm;   // what the open port was given, since it opened
    std::vector<std::pair<std::int64_t, ps5::pad::Vibration>> motors;
    int ports = 0, most_ports = 0, handles = 0, opens = 0, wrong = 0;
    bool refuse_port = false, fail_output = false;
    int refuse_format = 0;
    std::chrono::milliseconds slow_open{0};
    void Call(const std::string& what) { std::scoped_lock lock(mutex); calls.push_back(what); }
} console;
constexpr int kUser = 42, kPad = 7;
bool Eventually(auto&& done, std::chrono::milliseconds within = 2000ms) {
    for (const auto end = std::chrono::steady_clock::now() + within; std::chrono::steady_clock::now() < end;
         std::this_thread::sleep_for(1ms))
        if (done()) return true;
    return done();
}
} // namespace
extern "C" {
int sceUserServiceInitialize(void*) { return 0; }
int sceUserServiceTerminate() { return 0; }
int sceUserServiceGetInitialUser(std::int32_t* user) { *user = kUser; return 0; }
int sceUserServiceGetLoginUserIdList(void* list) {
    const std::int32_t ids[4] = {kUser, -1, -1, -1};
    std::memcpy(list, ids, sizeof(ids));
    return 0;
}
int scePadInit() { return 0; }
int scePadOpen(int user, int, int, const void*) {
    CHECK(user == kUser);
    std::scoped_lock lock(console.mutex);
    if (console.handles) return -1;
    ++console.handles;
    console.calls.push_back("pad open");
    return kPad;
}
int scePadGetHandle(int, int, int) { return -1; }
int scePadClose(int) {
    std::scoped_lock lock(console.mutex);
    if (console.handles) --console.handles;
    console.calls.push_back("pad close");
    return 0;
}
int scePadRead(int, ps5::pad::Data*, int) { return 0; }
int scePadReadState(int, ps5::pad::Data*) { return -1; }
int scePadSetVibrationMode(int handle, int mode) {
    std::scoped_lock lock(console.mutex);
    console.wrong += handle != kPad || console.handles == 0;
    console.calls.push_back(mode == 1 ? "advanced" : "compatible");
    return 0;
}
int scePadSetVibration(int handle, const ps5::pad::Vibration* vibration) {
    std::scoped_lock lock(console.mutex);
    console.wrong += handle != kPad || console.handles == 0;
    console.motors.emplace_back(Eden::RumbleClock(), *vibration);
    return 0;
}
int sceAudioOutInit() { return 0; }
int sceAudioOutOpen(int user, int type, int index, std::uint32_t grain, std::uint32_t rate, std::uint32_t format) {
    CHECK(user == kUser && type == 10 && index == 0 && grain == 256 && rate == 48000);
    std::this_thread::sleep_for(console.slow_open);
    std::scoped_lock lock(console.mutex);
    ++console.opens;
    if (console.refuse_port || static_cast<int>(format) == console.refuse_format) return -1;
    console.most_ports = std::max(console.most_ports, ++console.ports);
    console.calls.push_back("port open");
    console.pcm.clear();
    return format == 4 ? 304 : 301;
}
int sceAudioOutOutput(int handle, const void* samples) {
    if (!samples) return 0;
    {
        std::scoped_lock lock(console.mutex);
        console.wrong += console.ports != 1;
        if (console.fail_output) return -1;
        for (int i = 0; i < 512; ++i)
            console.pcm.push_back(handle == 304
                ? static_cast<std::int16_t>(static_cast<const float*>(samples)[i] * 32768.0f)
                : static_cast<const std::int16_t*>(samples)[i]);
    }
    std::this_thread::sleep_for(5333us);
    return 0;
}
int sceAudioOutClose(int) {
    std::scoped_lock lock(console.mutex);
    --console.ports;
    console.calls.push_back("port close");
    return 0;
}
}

namespace {
std::vector<std::int16_t> Play(FeelHit hit, float extra_seconds = 0.0f) {
    FeelVoices voices;
    voices.start(hit);
    std::vector<std::int16_t> pcm;
    std::int16_t block[512];
    while (voices.active() || pcm.empty()) {
        voices.render(block, 256);
        pcm.insert(pcm.end(), std::begin(block), std::end(block));
        CHECK(pcm.size() < 2 * 48000 * 2);
    }
    for (int i = 0; i < extra_seconds * 48000 / 256; ++i) {
        voices.render(block, 256);
        pcm.insert(pcm.end(), std::begin(block), std::end(block));
    }
    return pcm;
}
double Energy(const std::vector<std::int16_t>& pcm, int side, float from_ms = 0, float to_ms = 1e6f) {
    double sum = 0;
    for (std::size_t i = side; i < pcm.size(); i += 2) {
        const float ms = static_cast<float>(i / 2) / 48.0f;
        if (ms >= from_ms && ms < to_ms) sum += double(pcm[i]) * pcm[i] / (32700.0 * 32700.0);
    }
    return sum;
}
int Peak(const std::vector<std::int16_t>& pcm) {
    int peak = 0;
    for (const int s : pcm) peak = std::max(peak, std::abs(s));
    return peak;
}
void WriteWav(const std::string& file, const std::vector<std::int16_t>& pcm) {
    std::FILE* out = std::fopen(file.c_str(), "wb");
    CHECK(out != nullptr);
    const std::uint32_t bytes = static_cast<std::uint32_t>(pcm.size() * 2), riff = 36 + bytes, sixteen = 16,
                        rate = 48000, per_second = 192000;
    const std::uint16_t one = 1, two = 2, four = 4, bits = 16;
    const auto put = [out](const auto& value) { std::fwrite(&value, sizeof(value), 1, out); };
    std::fwrite("RIFF", 4, 1, out); put(riff); std::fwrite("WAVEfmt ", 8, 1, out);
    put(sixteen); put(one); put(two); put(rate); put(per_second); put(four); put(bits);
    std::fwrite("data", 4, 1, out); put(bytes); std::fwrite(pcm.data(), bytes, 1, out);
    std::fclose(out);
}

void CheckPatterns(const char* folder) {
    std::printf("%-11s %6s %6s %6s %8s %6s\n", "pattern", "ms", "left", "right", "largest", "motor");
    for (std::size_t i = 1; i < kFeelCount; ++i) {
        const Feel feel = static_cast<Feel>(i);
        const auto pcm = Play({feel, 1.0f, 1.0f, 0}, 0.05f);
        const float ms = feel_seconds(feel) * 1000.0f;
        int peak[2]{}, step = 0;
        std::size_t last = 0;
        for (std::size_t s = 0; s < pcm.size(); ++s) {
            peak[s & 1] = std::max(peak[s & 1], std::abs(int(pcm[s])));
            if (s >= 2) step = std::max(step, std::abs(pcm[s] - pcm[s - 2]));
            if (pcm[s]) last = s / 2;
        }
        // Starts and ends at nothing, silent afterwards, never at the rail.
        CHECK(pcm[0] == 0 && pcm[1] == 0);
        CHECK(std::abs(pcm[2]) < 700 && std::abs(pcm[3]) < 700);
        CHECK(last <= ms * 48.0f + 1);
        for (std::size_t s = last > 24 ? last - 24 : 0; s <= last; ++s) CHECK(std::abs(pcm[2 * s]) < 250 && std::abs(pcm[2 * s + 1]) < 250);
        CHECK(peak[0] <= 32700 && peak[1] <= 32700 && Peak(pcm) > 5000);
        // The steepest a pattern of 330 Hz and less can be at its level: a click would be steeper.
        CHECK(step < 2300);
        CHECK(ms <= (feel == Feel::launch ? 700.0f : feel == Feel::unlock ? 360.0f : 260.0f));
        FeelVoices voices;
        voices.start({feel, 1.0f, 1.0f, 0});
        int motor = 0;
        for (std::int64_t t = 0; voices.active(); t += 1'000'000) {
            CHECK(t < 1'000'000'000);
            const FeelMotors now = voices.motors(t);
            motor = std::max({motor, int(now.large), int(now.small)});
        }
        CHECK(voices.motors(2'000'000'000).large == 0 && voices.motors(2'000'000'000).small == 0);
        std::printf("%-11s %6.0f %5.0f%% %5.0f%% %8d %6d\n", feel_name(feel), ms, peak[0] / 327.0, peak[1] / 327.0, step, motor);
        if (folder) WriteWav(std::string(folder) + "/" + feel_name(feel) + ".wav", pcm);
    }
    // Weights as designed: a move is the lightest, the launch the heaviest; back is lower than select.
    CHECK(Peak(Play({Feel::tick})) < Peak(Play({Feel::back})) && Peak(Play({Feel::back})) < Peak(Play({Feel::click})));
    CHECK(Peak(Play({Feel::click})) < Peak(Play({Feel::launch})));
    // A page goes from the hand it left to the one it went to; mirrored it is the exact mirror.
    const auto right = Play({Feel::sweep, 1.0f, 1.0f, 0}), left = Play({Feel::sweep, 1.0f, -1.0f, 0});
    CHECK(Energy(right, 0, 0, 40) > 3 * Energy(right, 1, 0, 40) && Energy(right, 1, 80, 120) > 3 * Energy(right, 0, 80, 120));
    CHECK(right.size() == left.size());
    for (std::size_t i = 0; i < right.size(); i += 2) CHECK(right[i] == left[i + 1] && right[i + 1] == left[i]);
    // The launch builds up and lands at the end.
    const auto launch = Play({Feel::launch});
    CHECK(Energy(launch, 0, 0, 200) < Energy(launch, 0, 200, 400) && Energy(launch, 0, 520, 640) > 0);
    // Everything at once stays below full scale.
    FeelVoices voices;
    for (int i = 0; i < 6; ++i) voices.start({Feel::knock, 1.0f, 1.0f, 0});
    std::int16_t block[2 * 4800];
    voices.render(block, 4800);
    for (const int s : block) CHECK(std::abs(s) <= 32700);
    if (folder) {
        // Two seconds of running through a list and stopping at its end, as the setting's default plays it.
        FeelChooser chooser;
        std::vector<std::int16_t> run(2 * 48000 * 2);
        for (int i = 0; i <= 12; ++i) {
            const std::int64_t at = i ? 350'000'000 + (i - 1) * 110'000'000ll : 0;
            const CueEvent event(i == 12 ? Cue::boundary : Cue::focus, 1, true);
            const auto pcm = Play(chooser.choose({&event, 1}, FeelStrength::normal, at));
            for (std::size_t s = 0; s < pcm.size() && at * 48 / 1'000'000 * 2 + s < run.size(); ++s) run[at * 48 / 1'000'000 * 2 + s] = pcm[s];
        }
        WriteWav(std::string(folder) + "/running-a-list.wav", run);
    }
    std::puts("Patterns: start and end at zero, no clicks, no clipping, silent after, sides PASS");
}

void CheckChoice() {
    constexpr std::int64_t ms = 1'000'000;
    FeelChooser chooser;
    std::int64_t now = 1'000'000 * ms;
    const auto ask = [&](std::initializer_list<CueEvent> events, FeelStrength strength = FeelStrength::strong) {
        now += 1000 * ms;
        return chooser.choose(std::span(events.begin(), events.size()), strength, now);
    };
    CHECK(ask({}).feel == Feel::none);
    CHECK(ask({{Cue::focus, 0, true}}).feel == Feel::tick);
    CHECK(ask({{Cue::select, 0, true}}).feel == Feel::click);
    CHECK(ask({{Cue::toggle, 1, true}}).feel == Feel::toggle_on && ask({{Cue::toggle, -1, true}}).feel == Feel::toggle_off &&
          ask({{Cue::toggle, 0, true}}).feel == Feel::toggle);
    CHECK(ask({{Cue::slider, 1, true}}).feel == Feel::detent && ask({{Cue::slider, -2, true}}).feel == Feel::stop);
    CHECK(ask({{Cue::page, -1, true}}).side == -1.0f && ask({{Cue::page, 1, true}}).side == 1.0f);
    // One a frame, the heaviest.
    CHECK(ask({{Cue::select, 0, true}, {Cue::modal_open, 0, true}}).feel == Feel::rise);
    CHECK(ask({{Cue::error, 0, true}, {Cue::focus, 0, true}}).feel == Feel::knock);
    // Nothing for what the player did not cause, but a message and the game's start.
    for (int i = 0; i < static_cast<int>(kCueCount); ++i) {
        const Cue cue = static_cast<Cue>(i);
        CHECK((ask({{cue, 0, false}}).feel != Feel::none) == (cue == Cue::notify || cue == Cue::launch));
        CHECK((ask({{cue, 0, true}}).feel != Feel::none) == (cue != Cue::welcome && cue != Cue::resume));
        CHECK(ask({{cue, 0, true}}, FeelStrength::off).feel == Feel::none);
    }
    CHECK(ask({{Cue::select, 0, true}}, FeelStrength::light).gain < ask({{Cue::select, 0, true}}, FeelStrength::normal).gain);
    // Running: at most one every 60 ms, and lighter; a press after a rest is whole again.
    const CueEvent move(Cue::focus, 0, true);
    now += 1000 * ms;
    CHECK(chooser.choose({&move, 1}, FeelStrength::strong, now).gain == 1.0f);
    int felt = 0;
    for (int i = 1; i <= 60; ++i)  // a move every frame for a second
        if (const FeelHit hit = chooser.choose({&move, 1}, FeelStrength::strong, now + i * 16'666'667ll); hit.feel != Feel::none) {
            ++felt;
            CHECK(hit.gain < 0.6f);
        }
    CHECK(felt >= 14 && felt <= 16);
    now += 1000 * ms;
    CHECK(chooser.choose({&move, 1}, FeelStrength::strong, now + 1000 * ms).gain == 1.0f);
    std::puts("Cues: one a frame, by what the player did, rate limit and running PASS");
}

std::size_t Loud() {
    std::scoped_lock lock(console.mutex);
    return std::count_if(console.pcm.begin(), console.pcm.end(), [](int s) { return s != 0; });
}
std::size_t Given() { std::scoped_lock lock(console.mutex); return console.pcm.size(); }

void CheckPort() {
    const CueEvent click(Cue::select, 0, true), launch(Cue::launch);
    std::int32_t user = -1, pad = -1;
    CHECK(!radio_input_menu_pad(&user, &pad));
    // From the launcher to a game and back, twice.
    for (int round = 0; round < 2; ++round) {
        console.calls.clear();
        CHECK(radio_input_init() && radio_input_menu_pad(&user, &pad) && user == kUser && pad == kPad);
        console.slow_open = 40ms;
        {
            pe::ps5::MenuRumble rumble;
            // Neither starting nor a cue waits for the port; the cue is felt once it is open.
            const auto before = std::chrono::steady_clock::now();
            CHECK(rumble.start(user, pad, FeelStrength::normal));
            rumble.play({&click, 1});
            CHECK(std::chrono::steady_clock::now() - before < 20ms);
            CHECK(rumble.playing());
            CHECK(Eventually([] { return Loud() > 1000; }));
            CHECK(Eventually([&] { return !rumble.playing(); }));
            // Then nothing but silence, and the same pattern as drawn on its own.
            const std::size_t felt = Loud();
            CHECK(Eventually([from = Given()] { return Given() > from + 512 * 10; }));
            CHECK(Loud() == felt);
            {
                std::scoped_lock lock(console.mutex);
                const auto alone = Play({Feel::click, 0.70f, 1.0f, 0});
                const auto first = std::find_if(console.pcm.begin(), console.pcm.end(), [](int s) { return s != 0; });
                const std::size_t at = (first - console.pcm.begin()) / 512 * 512;
                CHECK(std::equal(alone.begin(), alone.end(), console.pcm.begin() + at));
            }
            // Turned off: the port goes, and a cue asks for nothing. On again: it comes back.
            rumble.set_strength(FeelStrength::off);
            CHECK(Eventually([] { std::scoped_lock lock(console.mutex); return console.ports == 0; }));
            rumble.play({&click, 1});
            CHECK(!rumble.playing());
            rumble.set_strength(FeelStrength::strong);
            rumble.play({&click, 1});
            CHECK(Eventually([] { std::scoped_lock lock(console.mutex); return console.ports == 1; }));
            CHECK(Eventually([] { return Loud() > 1000; }));
            CHECK(Eventually([&] { return !rumble.playing(); }));
            // The launch, felt whole within the frontend's 0.95 s, then everything closed.
            const auto launched = std::chrono::steady_clock::now();
            rumble.play({&launch, 1});
            CHECK(Eventually([&] { return !rumble.playing(); }));
            const auto took = std::chrono::steady_clock::now() - launched;
            CHECK(took > 550ms && took < 900ms);
            const auto stopping = std::chrono::steady_clock::now();
            rumble.stop();
            CHECK(std::chrono::steady_clock::now() - stopping < 100ms);
            rumble.play({&click, 1});  // too late: nothing
            CHECK(!rumble.playing() && console.ports == 0);
        }
        console.slow_open = 0ms;
        radio_input_shutdown();
        CHECK((console.calls == std::vector<std::string>{"pad open", "port open", "advanced", "port close", "compatible",
                                                        "port open", "advanced", "port close", "compatible", "pad close"}));
        CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Vibration) == 0);
        // The game: its pad, its stream, its own rumble.
        CHECK(scePadOpen(kUser, 0, 0, nullptr) == kPad);
        {
            Eden::RumbleInbox inbox;
            Eden::HapticStream game(inbox);
            CHECK(game.Ensure(kUser, kPad));
            CHECK(Eventually([] { return Given() > 512 * 4; }));
            CHECK(Loud() == 0);
            inbox.sides[0].Push({.time_ns = Eden::RumbleClock(), .low_amplitude = 0.5f});
            CHECK(Eventually([] { return Loud() > 100; }));
        }
        scePadClose(kPad);
        CHECK(console.ports == 0);
    }
    CHECK(console.most_ports == 1 && console.wrong == 0);
    std::puts("Port: opened aside, felt as drawn, off and on, closed before the pad, a game's and back PASS");

    // No port: the motors, in pulses that end; nothing for what they cannot say.
    CHECK(radio_input_init());
    console.refuse_port = true;
    {
        pe::ps5::MenuRumble rumble;
        CHECK(rumble.start(kUser, kPad, FeelStrength::strong));
        const int before = console.opens;
        CHECK(Eventually([] { std::scoped_lock lock(console.mutex); return console.opens >= 2; }));
        (void)before;
        std::this_thread::sleep_for(20ms);
        { std::scoped_lock lock(console.mutex); console.motors.clear(); }
        const CueEvent move(Cue::focus, 0, true);
        rumble.play({&move, 1});
        CHECK(Eventually([&] { return !rumble.playing(); }));
        { std::scoped_lock lock(console.mutex); CHECK(console.motors.empty()); }
        rumble.play({&click, 1});
        CHECK(Eventually([] { std::scoped_lock lock(console.mutex); return console.motors.size() == 2; }));
        {
            std::scoped_lock lock(console.mutex);
            CHECK(console.motors[0].second.small_motor == 150 && console.motors[1].second.small_motor == 0);
            const auto length = (console.motors[1].first - console.motors[0].first) / 1'000'000;
            CHECK(length >= 25 && length < 60);
        }
        // The port comes after all (the system had not taken it back from a game yet).
        console.refuse_port = false;
        CHECK(Eventually([] { std::scoped_lock lock(console.mutex); return console.ports == 1; }, 3000ms));
        rumble.play({&click, 1});
        CHECK(Eventually([] { return Loud() > 1000; }));
        // It dies: the next cue is the motors'.
        { std::scoped_lock lock(console.mutex); console.fail_output = true; }
        CHECK(Eventually([] { std::scoped_lock lock(console.mutex); return console.ports == 0; }));
        { std::scoped_lock lock(console.mutex); console.motors.clear(); console.refuse_port = true; }
        std::this_thread::sleep_for(20ms);
        rumble.play({&click, 1});
        CHECK(Eventually([] {
            std::scoped_lock lock(console.mutex);
            return console.motors.size() >= 2 && console.motors.back().second.small_motor == 0;
        }));
    }
    radio_input_shutdown();
    console.refuse_port = console.fail_output = false;
    CHECK(console.ports == 0 && console.handles == 0 && console.wrong == 0);
    CHECK(Eden::AudioPortsOpen(Eden::AudioPortKind::Vibration) == 0);

    // A port that takes floats only.
    CHECK(radio_input_init());
    console.refuse_format = 1;
    {
        pe::ps5::MenuRumble rumble;
        CHECK(rumble.start(kUser, kPad, FeelStrength::strong));
        rumble.play({&click, 1});
        CHECK(Eventually([] { return Loud() > 1000; }));
    }
    radio_input_shutdown();
    CHECK(console.ports == 0 && console.wrong == 0);

    // Off from the start: the pad and the ports are not touched at all.
    console.refuse_format = 0;
    CHECK(radio_input_init());
    console.calls.clear();
    console.motors.clear();
    {
        pe::ps5::MenuRumble rumble;
        CHECK(rumble.start(kUser, kPad, FeelStrength::off));
        rumble.play({&click, 1});
        std::this_thread::sleep_for(20ms);
    }
    CHECK(console.calls.empty() && console.motors.empty());
    radio_input_shutdown();
    std::puts("Motors: short pulses, the port's return and its loss; floats; off touches nothing PASS");
}
} // namespace

namespace {
// An achievement's cheer over a game's rumble (RumbleMixer, pad_haptics.h), on a clock of the check's own.
void CheckOverGame() {
    using namespace Eden;
    const auto pcm = feel_pcm(Feel::unlock);
    const RumbleExtra cheer{.pcm = pcm.data(), .frames = std::uint32_t(pcm.size() / 2), .motor = 110, .motor_ns = 45'000'000};
    CHECK(cheer.frames >= 48 * 330 && cheer.frames <= 48 * 360 && Peak(pcm) < 32700 * 45 / 100);
    constexpr int kBlocks = 160;
    // The same second of a game with and without it: silent, light, at full scale, stopping midway.
    const auto play = [&](int game, bool with, RumbleFeel feel, bool floats) {
        RumbleInbox inbox;
        rumble_feel = feel;
        inbox.sides[0].attached = true;
        RumbleMixer mixer{inbox};
        std::vector<std::int16_t> all;
        const std::int64_t start = RumbleClock() + 1'000'000'000;
        for (int b = 0; b < kBlocks; ++b) {
            const std::int64_t now = start + b * (256 * 1'000'000'000ll / 48000);
            const float level = game == 0 ? 0.0f : game == 1 ? 0.3f : 1.0f;
            if (b % 8 == 0)
                for (auto& side : inbox.sides)
                    side.Push({.time_ns = now, .low_amplitude = game == 3 && b > 60 ? 0.0f : level * (b % 16 ? 1.0f : 0.8f),
                               .low_hz = 160.0f, .high_amplitude = level * 0.2f, .high_hz = 320.0f});
            if (with && b == 40) inbox.Add(cheer, 0.7f);
            std::int16_t block[512];
            float f32[512];
            mixer.Render(now, 256, block, floats ? f32 : nullptr);
            for (int i = 0; floats && i < 512; ++i) CHECK(f32[i] == block[i] / 32768.0f);
            all.insert(all.end(), std::begin(block), std::end(block));
        }
        rumble_feel = RumbleFeel::Faithful;
        return all;
    };
    for (const auto feel : {RumbleFeel::Faithful, RumbleFeel::Stronger})
        for (int game = 0; game < 4; ++game) {
            const auto alone = play(game, false, feel, false), both = play(game, true, feel, true);
            const std::size_t from = 40 * 512, to = from + pcm.size();
            double added = 0, asked = 0;
            int jump = 0, last[2]{};
            for (std::size_t i = 0; i < both.size(); ++i) {
                const int more = both[i] - alone[i];
                if (i < from || i >= to) { CHECK(more == 0); continue; }
                // Only the pattern's own share, never past the end of the range nor turned round.
                const int whole = int(std::lround(pcm[i - from] * 0.7f));
                CHECK(std::abs(more) <= std::abs(whole) + 1 && (more == 0 || (more > 0) == (whole > 0) || std::abs(more) <= 1));
                CHECK(std::abs(int(both[i])) <= std::max(32700, std::abs(int(alone[i]))));
                if (game == 0 && feel == RumbleFeel::Faithful) CHECK(std::abs(more - whole) <= 1);
                jump = std::max(jump, std::abs(more - last[i & 1]));
                last[i & 1] = more;
                added += double(more) * more;
                asked += double(whole) * whole;
            }
            CHECK(jump < 700);
            const double share = std::sqrt(added / asked);
            CHECK(game != 0 || share > 0.99);
            CHECK(game != 1 || share > (feel == RumbleFeel::Faithful ? 0.9 : 0.4));
            std::printf("over a game (%s, %s): %3.0f%% of it is felt, largest step %d\n",
                        feel == RumbleFeel::Faithful ? "faithful" : "stronger",
                        game == 0 ? "silent" : game == 1 ? "light" : game == 2 ? "full" : "full, then silent", share * 100, jump);
        }
    // The motors: one pulse while the game leaves them still, none over a game's, and the game's at once.
    RumbleInbox inbox;
    RumbleMixer mixer{inbox};
    inbox.Add(cheer, 1.0f);
    CHECK(inbox.extra == nullptr && mixer.TakeMotors() == MotorLevels{});  // no controller: not kept for later
    inbox.sides[0].attached = true;
    inbox.Add(cheer, 0.7f);
    const auto on = std::chrono::steady_clock::now();
    CHECK((mixer.TakeMotors() == MotorLevels{0, 77}) && mixer.HeldMotors() == MotorLevels{});
    CHECK(Eventually([&] { return mixer.TakeMotors() == MotorLevels{}; }));
    CHECK(std::chrono::steady_clock::now() - on >= 44ms && std::chrono::steady_clock::now() - on < 80ms);
    inbox.Add(cheer, 0.7f);
    CHECK((mixer.TakeMotors() == MotorLevels{0, 77}));
    inbox.sides[0].Push({.time_ns = RumbleClock(), .low_amplitude = 0.2f});
    CHECK((mixer.TakeMotors() == MotorLevels{51, 0}));
    inbox.Add(cheer, 0.7f);
    CHECK((mixer.TakeMotors() == MotorLevels{51, 0}));
    inbox.sides[0].Push({.time_ns = RumbleClock()});
    (void)mixer.TakeMotors();
    CHECK(mixer.TakeMotors() == MotorLevels{});
    // Through a game's own stream: no second port, and off is off.
    CHECK(feel_gain(FeelStrength::off) == 0.0f);
    CHECK(scePadOpen(kUser, 0, 0, nullptr) == kPad);
    {
        RumbleInbox mine;
        HapticStream game(mine);
        CHECK(game.Ensure(kUser, kPad));
        const int opens = console.opens;
        mine.Add(cheer, 0.7f);
        CHECK(Eventually([] { return Loud() > 10000; }));
        CHECK(console.opens == opens && console.ports == 1);
    }
    scePadClose(kPad);
    CHECK(console.ports == 0 && console.most_ports == 1);
    std::puts("An achievement over a game: the game's samples unchanged, no clipping, motors only when idle, one port PASS");
}
} // namespace

int main(int argc, char** argv) {
    CheckPatterns(argc > 1 ? argv[1] : nullptr);
    CheckChoice();
    CheckPort();
    CheckOverGame();
    return 0;
}
