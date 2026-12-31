// SPDX-License-Identifier: GPL-3.0-or-later
#include "input_recording.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include "display_refresh.h"
#include "hid_core/resources/mouse/jcms_input.h"
#include "input_replay.h"
#include "input_tape.h"
#include "storage_paths.h"
#include "storage_writes.h"

namespace Eden::InputRecording {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto kLook = std::chrono::milliseconds(5);     // between two looks at the pictures
constexpr std::uint64_t kSaveMs = 5'000, kClockMs = 10'000, kStatusMs = 5'000;
constexpr std::uint64_t kMotionMs = 15;                  // motion alone is recorded at most this often

std::string PathOf(const char* value) {
    const std::string name{value};
    return name.find('/') != std::string::npos ? name : DataDir() + "/logs/" + name;
}
const char* Switch(const char* value) { return value != nullptr && value[0] != '\0' ? value : nullptr; }

class Run {
public:
    Run(Session session_, const char* record, const char* replay_file) : session{std::move(session_)} {
        base_frame = Display::gameplay_frame.load(std::memory_order_relaxed);
        if (replay_file != nullptr) OpenReplay(PathOf(replay_file));
        if (record != nullptr) {
            record_path = PathOf(record);
            file = std::fopen(record_path.c_str(), "wb");
            if (file == nullptr) {
                std::fprintf(stderr, "EDEN_INPUT_RECORD cannot write %s\n", record_path.c_str());
            } else {
                writer.Begin({session.title, static_cast<std::uint32_t>(Display::game_millihertz.load(std::memory_order_relaxed)),
                              session.game_version, session.emulator_version, session.game_file});
                std::fprintf(stderr, "EDEN_INPUT_RECORD begin file=%s pictures=%d\n", record_path.c_str(), session.next_picture ? 1 : 0);
            }
        }
        worker = std::jthread([this](std::stop_token stop) { Work(stop); });
    }
    ~Run() {
        worker.request_stop();
        worker.join();
        if (replay && !replay->Over()) {
            replay->Stop("the game stopped");
            Report();
            WriteStatus();
        }
        if (file == nullptr) return;
        writer.End(Frame(), Ms());
        Save();
        std::fclose(file);
        std::fprintf(stderr, "EDEN_INPUT_RECORD end file=%s states=%llu scenes=%llu pictures=%llu frames=%u seconds=%u bytes=%llu\n",
                     record_path.c_str(), Ull(states), Ull(scenes), Ull(pictures), Frame(), Ms() / 1000, Ull(written));
    }

    bool Pass(std::size_t player, std::span<const ps5::pad::Data> samples) {
        if (player >= Tape::kPlayers) return true;
        std::lock_guard lock(mutex);
        if (replay && !replay->Over() && !feeding) {
            for (const auto& sample : samples) {
                const bool pressed = Tape::Of(sample).Pressed();
                // (a button that is down since before the replay began is not somebody taking over)
                let_go[player] = let_go[player] || !pressed || Ms() > 3'000;
                if (pressed && let_go[player]) {
                    replay->Stop(player == 0 ? "a controller or the test tool took over" : "another player's controller took over");
                    Report();
                    break;
                }
            }
            if (!replay->Over()) return false;
        }
        if (file != nullptr)
            for (const auto& sample : samples) Record(player, Tape::Of(sample));
        return true;
    }

    void Play(const std::function<void(std::size_t, const ps5::pad::Data&)>& consume, const std::function<void(std::size_t)>& restart_motion) {
        std::array<std::optional<ps5::pad::Data>, Tape::kPlayers> due{};
        bool begins = false, ends = false;
        {
            std::lock_guard lock(mutex);
            if (!replay || released) return;
            begins = !begun;
            begun = true;
            replay->Tick(Frame(), Ms(), [](const Tape::MouseMove& m) {
                Service::HID::JcmsInput::Move(m.player, m.hands, m.surface != 0, m.dx, m.dy);
            });
            const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
            for (std::size_t player = 0; player < due.size(); ++player)
                if (plays[player]) due[player] = Tape::ToData(replay->Now(player), us);
            ends = released = replay->Over(); // (its last state is nothing pressed)
            if (ends) Report();
            feeding = true;
        }
        for (std::size_t player = 0; player < due.size(); ++player) {
            if (!due[player]) continue;
            if (begins) restart_motion(player);
            consume(player, *due[player]);
            if (ends) restart_motion(player);
        }
        std::lock_guard lock(mutex);
        feeding = false;
    }

    void Mouse(const Tape::MouseMove& move) {
        std::lock_guard lock(mutex);
        if (file == nullptr) return;
        writer.Add(Frame(), Ms(), move);
        ++states;
    }

private:
    static unsigned long long Ull(std::uint64_t value) { return value; }
    std::uint32_t Frame() const { return Display::gameplay_frame.load(std::memory_order_relaxed) - base_frame; }
    std::uint32_t Ms() const {
        return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count());
    }

    void OpenReplay(const std::string& path) {
        std::vector<std::uint8_t> bytes;
        if (std::FILE* in = std::fopen(path.c_str(), "rb")) {
            std::array<std::uint8_t, 65536> part;
            for (std::size_t got; (got = std::fread(part.data(), 1, part.size(), in)) > 0;) bytes.insert(bytes.end(), part.begin(), part.begin() + got);
            std::fclose(in);
        }
        Tape::Recording tape = Tape::Reader::Read(bytes);
        if (bytes.empty()) tape.error = "no such file";
        if (tape.error.empty() && tape.header.title != session.title) tape.error = "a recording of another game";
        if (tape.error.empty() && tape.events.empty()) tape.error = "nothing was pressed in it";
        const std::string error = tape.error;
        std::fprintf(stderr, "EDEN_INPUT_REPLAY begin file=%s states=%zu scenes=%zu frames=%u complete=%d version=%s this_version=%s pictures=%d\n",
                     path.c_str(), tape.events.size(), tape.scenes.size(), tape.frames, tape.complete ? 1 : 0,
                     tape.header.game_version.c_str(), session.game_version.c_str(), session.next_picture ? 1 : 0);
        replay.emplace(std::move(tape));
        for (std::size_t player = 0; player < plays.size(); ++player) plays[player] = replay->Uses(player);
        if (!error.empty()) replay->Stop(error);
        if (replay->Over()) Report();
        WriteStatus();
    }

    void Record(std::size_t player, const Tape::State& state) {
        auto& last = recorded[player];
        const std::uint32_t ms = Ms();
        if (last.known && state.SameKeys(last.state) && (!state.Moved(last.state) || ms - last.ms < kMotionMs)) return;
        if (!last.known && state == Tape::State{}) return;
        writer.Add(Frame(), ms, static_cast<std::uint8_t>(player), state);
        last = {state, ms, true};
        ++states;
    }

    void Report() {
        const auto& r = *replay;
        std::fprintf(stderr, "EDEN_INPUT_REPLAY end how=%s frame=%lld of=%u scenes_hit=%d missed=%d of=%zu waited_ms=%llu difference=%.1f reason=%s\n",
                     r.phase == Tape::Replay::Phase::done ? "done" : "stopped", static_cast<long long>(r.furthest), r.Tape().frames, r.hits,
                     r.missed, r.Tape().scenes.size(), Ull(r.waited_ms), static_cast<double>(r.hits ? r.distance_sum / static_cast<float>(r.hits) : 0.0f),
                     r.reason.c_str());
        status_due = true;
    }

    // One small file the test tool polls: written on this module's thread, every 5 s and at the end.
    void WriteStatus() {
        char text[512];
        int size = 0;
        {
            std::lock_guard lock(mutex);
            const auto& r = *replay;
            static constexpr const char* kPhase[] = {"playing", "waiting", "done", "lost"};
            size = std::snprintf(text, sizeof text,
                                 "{\"phase\": \"%s\", \"frame\": %lld, \"frames\": %u, \"scenes\": %zu, \"next_scene\": %zu, \"hit\": %d, \"missed\": %d, "
                                 "\"difference\": %.2f, \"waited_ms\": %llu, \"offset\": %lld, \"complete\": %s, \"ms\": %u, \"reason\": \"%s\"}\n",
                                 kPhase[static_cast<int>(r.phase)], static_cast<long long>(r.furthest), r.Tape().frames, r.Tape().scenes.size(), r.Next(),
                                 r.hits, r.missed, static_cast<double>(r.hits ? r.distance_sum / static_cast<float>(r.hits) : 0.0f), Ull(r.waited_ms),
                                 static_cast<long long>(r.offset), r.Tape().complete ? "true" : "false", Ms(), r.reason.c_str());
            status_due = false;
        }
        if (size <= 0) return;
        if (std::FILE* out = std::fopen((DataDir() + "/logs/input-replay.txt").c_str(), "wb")) {
            std::fwrite(text, 1, std::min<std::size_t>(static_cast<std::size_t>(size), sizeof text - 1), out);
            std::fclose(out);
        }
    }

    void Work(std::stop_token stop) {
        // When each of the last frames came: a picture's own frame is the one that was there when it was presented.
        std::array<std::pair<std::uint64_t, std::uint32_t>, 256> frames{};
        std::size_t newest = 0;
        std::uint32_t last_save = 0, last_clock = 0, last_status = 0;
        Picture picture;
        while (!stop.stop_requested()) {
            const std::uint32_t frame = Frame(), ms = Ms();
            if (frame != frames[newest].second) {
                newest = (newest + 1) % frames.size();
                frames[newest] = {static_cast<std::uint64_t>(std::chrono::nanoseconds(Clock::now().time_since_epoch()).count()), frame};
            }
            for (int n = 0; n < 64 && session.next_picture && session.next_picture(picture); ++n) {
                if (picture.bgra.size() < std::size_t{Tape::kPictureW} * Tape::kPictureH * 4) continue;
                std::size_t at = newest;
                for (std::size_t i = 1; i < frames.size() && frames[at].first > picture.time_ns; ++i) at = (at + frames.size() - 1) % frames.size();
                Look(frames[at].second, ms, Tape::MakeGrid(picture.bgra.data()));
            }
            if (file != nullptr) {
                if (ms - last_clock >= kClockMs) {
                    last_clock = ms;
                    std::lock_guard lock(mutex);
                    writer.Clock(frame, ms);
                }
                if (ms - last_save >= kSaveMs) {
                    last_save = ms;
                    Save();
                }
            }
            if (replay && StatusDue(ms - last_status)) {
                last_status = ms;
                WriteStatus();
            }
            std::this_thread::sleep_for(kLook);
        }
    }
    bool StatusDue(std::uint32_t since) {
        std::lock_guard lock(mutex);
        return status_due || (since >= kStatusMs && !replay->Over());
    }
    void Look(std::uint32_t frame, std::uint32_t ms, const Tape::Grid& grid) {
        ++pictures;
        if (file != nullptr) {
            if (const auto found = finder.Feed(frame, ms, grid); found && found->fresh) {
                std::lock_guard lock(mutex);
                writer.Add(found->scene);
                ++scenes;
            }
        }
        std::lock_guard lock(mutex);
        if (replay) replay->Picture(frame, ms, grid);
    }
    void Save() {
        std::vector<std::uint8_t> bytes;
        {
            std::lock_guard lock(mutex);
            bytes.swap(writer.bytes);
        }
        if (bytes.empty()) return;
        const auto start = Clock::now();
        std::fwrite(bytes.data(), 1, bytes.size(), file);
        std::fflush(file);
        written += bytes.size();
        StorageWrites::Wrote("input", bytes.size(), 1, static_cast<std::uint64_t>(std::chrono::nanoseconds(Clock::now() - start).count()));
    }

    struct Last {
        Tape::State state{};
        std::uint32_t ms = 0;
        bool known = false;
    };
    const Session session;
    const Clock::time_point began = Clock::now();
    std::uint32_t base_frame = 0;
    std::mutex mutex; // writer, replay, recorded and what follows; held for microseconds
    Tape::Writer writer;
    std::optional<Tape::Replay> replay;
    std::array<Last, Tape::kPlayers> recorded{};
    std::array<bool, Tape::kPlayers> plays{}, let_go{};
    bool begun = false, released = false, feeding = false, status_due = false;
    std::uint64_t states = 0;
    // This module's thread alone (and the destructor, after it).
    Tape::SceneFinder finder;
    std::FILE* file = nullptr;
    std::string record_path;
    std::uint64_t scenes = 0, pictures = 0, written = 0;
    std::jthread worker;
};

// Begin and End against the thread that reads the controllers. Recursive: the samples Play gives out come back through Pass.
std::recursive_mutex run_mutex;
std::unique_ptr<Run> run;
} // namespace

std::atomic<bool> detail::on{false};

void Begin(Session session) {
    const char* const record = Switch(std::getenv("EDEN_INPUT_RECORD"));
    const char* const replay = Switch(std::getenv("EDEN_INPUT_REPLAY"));
    End();
    if (record == nullptr && replay == nullptr) return;
    std::lock_guard lock(run_mutex);
    run = std::make_unique<Run>(std::move(session), record, replay);
    detail::on = true;
}
void End() {
    std::lock_guard lock(run_mutex);
    detail::on = false;
    run.reset();
}
bool detail::PassOn(std::size_t player, std::span<const ps5::pad::Data> samples) {
    std::lock_guard lock(run_mutex);
    return !run || run->Pass(player, samples);
}
void detail::PlayOn(const std::function<void(std::size_t, const ps5::pad::Data&)>& consume, const std::function<void(std::size_t)>& restart_motion) {
    std::lock_guard lock(run_mutex);
    if (run) run->Play(consume, restart_motion);
}
void MoveMouse(std::size_t player, std::uint32_t hands, bool surface, int dx, int dy) {
    if (detail::on.load(std::memory_order_relaxed)) {
        std::lock_guard lock(run_mutex);
        if (run) run->Mouse({static_cast<std::uint8_t>(player), static_cast<std::uint8_t>(hands), surface, dx, dy});
    }
    Service::HID::JcmsInput::Move(player, hands, surface, dx, dy);
}
} // namespace Eden::InputRecording
