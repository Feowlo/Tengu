// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// What the player sees of a game's start that fails or stalls before its first picture. Without
// it the loading screen stayed up for good: a digging game's version 3.2.0 was refused its heap
// (SetHeapSize, 0xce01) and never showed a picture, and nothing said so.
//
// The session's input thread calls Step a few hundred times a second until the first picture
// (then never again: a game that runs costs nothing). Two things end the wait:
//
// - A hard sign (boot_watch.h, guest_fault.h): the game broke into the debugger (svcBreak), threw
//   a fatal error, ended itself or its code crashed. The loading screen then says the game could
//   not start, why in a few words (out of memory when a memory request was refused just before)
//   and its error code as the console writes it. The log (and the launcher's notice, when leaving
//   goes back to the launcher) gets the details.
// - No progress (the stall check, EDEN_BOOT_STALL_S, 90 s by default, 0 = off): for that long, in
//   every 5 s sample, the game's code ran less than a quarter of one guest core (kGuestBusy:
//   boot_watch.h, GuestRan), the process as a whole worked less than EDEN_BOOT_STALL_CPU percent
//   of one core (75 by default) above its quietest sample of this start (the host's own threads,
//   the loading screen's among them, cost a share of their own whatever the game does: on the
//   console that share alone was over 75%, and an absolute limit never let the check fire), the
//   game read no file, no large file it waits for was being prepared (boot_watch.h, PrepareWait)
//   and the loading steps did not move. Slow cold starts work through their
//   silent parts (shaders being built, data unpacked on a core, files read), so this is a game
//   that waits for something that never comes. The screen asks; the game keeps loading behind the
//   question, and the question goes away by itself if the start moves again. A quiet stretch of
//   10 s or more is logged every 15 s with these figures.
//
// What the player can do there, both screens alike:
// - Cross: back to where the game was started from (Begin): the launcher's Library or Home page
//   (Home also when that is not known), or the PS5's home screen for a game started from it (a
//   forwarded --rom launch: Tengu closes).
// - Square: the game starts again, the same way (main.cpp: the session ends and the same file is
//   started as a guest fault's restart is, with the same origin).
// - Triangle: the PS5's home screen, whatever the origin (offered when Cross does not go there).
// - Nothing for kReturnAfter: what Cross does, said in a countdown.
// - Circle: the countdown stops. On the failure screen it only stops (the words can be read at
//   leisure); on the stuck screen the question goes too, and the wait goes on: another full
//   period without progress asks again, with a new countdown.
//
// A start that ran out of memory, with the console memory size on Auto and a larger size left
// (memory_size.h, more_memory): no screen; the game starts again at once with the larger size.
//
// A first picture ends it all, a notice on the screen included (a game that went on after its
// svcBreak, which a console would have ended). The log then says how long the start took and its
// longest stretch without progress, to check the stall limit against real starts.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include "boot_watch.h"
#include "diagnostics.h"
#include "hud.h"

namespace Eden {
class BootMonitor {
public:
    using Clock = std::chrono::steady_clock;
    using Place = BootWatch::Place;
    static constexpr std::chrono::seconds kReturnAfter{60};
    static constexpr std::chrono::seconds kSample{5};
    static constexpr uint32_t kGuestBusy = 25;  // percent of one guest core running the game's code
    // What the session does when Step returns.
    struct Leave {
        bool failed = false;        // the start failed (message: the launcher's notice)
        bool game_exited = false;   // the game ended itself and then showed a picture after all
        Place to = Place::home;     // where the player leaves for
        std::string message;
        bool restart = false;       // start the game again instead (Square)
        bool more_memory = false;   // ... with a larger console memory size (restart is set too)
    };
    // Asked when a start fails for want of memory: true when the game is to start again with a
    // larger console memory size (memory_size.h, Grow). Unset: the failure screen, as always.
    std::function<bool(const std::string& why)> more_memory;

    // Seconds without progress before the player is asked; 0: never.
    static int StallSeconds() {
        static const int seconds = [] {
            const char* value = std::getenv("EDEN_BOOT_STALL_S");
            return value != nullptr && *value != '\0' ? std::clamp(std::atoi(value), 0, 3600) : 90;
        }();
        return seconds;
    }
    // The process's CPU use above its quietest sample, in percent of one core, that counts as work.
    static int StallCpuPercent() {
        static const int percent = [] {
            const char* value = std::getenv("EDEN_BOOT_STALL_CPU");
            return value != nullptr && *value != '\0' ? std::clamp(std::atoi(value), 1, 1600) : 75;
        }();
        return percent;
    }

    // Before the game loads. origin: where it was started from, which Cross goes back to.
    void Begin(Place place) {
        BootWatch::Begin();
        ClearNotice();
        origin = place;
        state = State::watching;
        start = last_progress = last_sample = Clock::now();
        last_cpu = ProcessCpuNs();
        cpu_clock = last_cpu >= 0;
        last_reads = 0;
        last_guest_ns = 0;
        last_prepares = 0;
        last_step = last_built = ~0u;
        last_busy = last_guest = 0;
        quietest = ~0u;
        longest_quiet = 0;
        last_quiet_report = start;
        char line[300];
        std::snprintf(line, sizeof(line),
                      "Watching the start until its first picture (from %s): the stall limit is %d s%s "
                      "(no progress: guest code under %u%% of a core, process work under %d%% of a core over its "
                      "quietest, no file read, no loading step)",
                      Name(origin), StallSeconds(), StallSeconds() > 0 ? "" : " (off)", kGuestBusy, StallCpuPercent());
        Report("boot", line);
        if (!cpu_clock) Report("boot", "The process CPU clock cannot be read: the stall check goes by the other signs");
    }
    // The session ends (the player left, the game failed or stopped). A notice stays on the screen
    // while the game stops; the next start clears it (Loading::Set).
    void End() {
        BootWatch::End();
        state = State::done;
    }
    bool Active() const { return state != State::done; }

    // Another screen has the player's buttons and the game waits for its answer (pad_screen.h): that
    // is no stall. False when the start has failed: Step then goes on as always.
    bool Hold() {
        if (state == State::failed || state == State::done || !BootWatch::Booting()) return false;
        if (state == State::stuck) {
            Keep(Clock::now());
        } else {
            last_progress = Clock::now();
        }
        cross_held = circle_held = triangle_held = square_held = true;
        return true;
    }

    // cross, circle, triangle, square: whether those buttons are down on any controller now.
    std::optional<Leave> Step(bool cross, bool circle, bool triangle, bool square) {
        const auto now = Clock::now();
        if (!BootWatch::Booting()) {  // the first picture
            const double seconds = Seconds(now - start);
            char line[200];
            std::snprintf(line, sizeof(line),
                          "First picture %.1f s after the start; its longest stretch without progress %.0f s "
                          "(the stall limit is %d s; the process's quietest sample %u%% of a core)",
                          seconds, std::max(longest_quiet, Seconds(now - last_progress)), StallSeconds(),
                          quietest == ~0u ? 0u : quietest);
            Report("boot", line);
            if (state != State::watching) Report("boot", "The game showed a picture: the notice is withdrawn");
            ClearNotice();
            state = State::done;
            if (BootWatch::exited.load()) return Leave{false, true, origin, {}, false};
            return std::nullopt;
        }
        // A button counts once the screen has seen it up.
        const bool cross_pressed = cross && !cross_held, circle_pressed = circle && !circle_held,
                   triangle_pressed = triangle && !triangle_held, square_pressed = square && !square_held;
        cross_held = cross;
        circle_held = circle;
        triangle_held = triangle;
        square_held = square;
        if (state != State::failed) {
            if (auto failure = BootWatch::TakeFailure(); failure.kind != BootWatch::Kind::none) {
                if (ShowFailure(failure, now)) {
                    ClearNotice();
                    state = State::done;
                    return Leave{true, false, origin, {}, true, true};
                }
                return std::nullopt;
            }
            if (now - last_sample >= kSample) Sample(now);
        }
        if (state == State::watching) {
            if (StallSeconds() > 0 && now - last_progress >= std::chrono::seconds(StallSeconds())) {
                char line[300];
                std::snprintf(line, sizeof(line),
                              "No progress for %.0f s while the game starts (guest code %u%% of a core, process %u%% "
                              "of a core, its quietest %u%%; no file read, no loading step): asking the player; "
                              "Cross or 60 s leave for %s",
                              Seconds(now - last_progress), last_guest, last_busy, quietest == ~0u ? 0u : quietest,
                              Name(origin));
                Report("boot", line);
                state = State::stuck;
                StartCountdown(now);
                Show(2, 0, 0);
            }
            return std::nullopt;
        }
        if (state == State::stuck)
            Loading::notice_seconds.store(QuietSeconds(now), std::memory_order_relaxed);
        else if (auto more = BootWatch::TakeFailure(); more.kind != BootWatch::Kind::none)
            Report("boot failed", ("Then: " + more.detail).c_str());
        const char* what = state == State::stuck ? "the stalled start" : "the failed start";
        if (square_pressed) {
            Report("boot", (std::string("The player starts the game again after ") + what + " (Square)").c_str());
            return Leave{state == State::failed, false, origin, {}, true};
        }
        if (cross_pressed || triangle_pressed) {
            const Place to = cross_pressed ? origin : Place::ps5_home;
            Report("boot", (std::string("The player left ") + what + (cross_pressed ? " (Cross) for " : " (Triangle) for ") +
                            Name(to)).c_str());
            return Leave{state == State::failed, false, to, state == State::failed ? message : std::string{}, false};
        }
        if (counting && now >= countdown_end) {
            Report("boot", (std::string("No button for 60 s on ") + what + ": leaving for " + Name(origin)).c_str());
            return Leave{state == State::failed, false, origin, state == State::failed ? message : std::string{}, false};
        }
        if (circle_pressed && state == State::stuck) {
            Report("boot", "The player keeps waiting for the stalled start (Circle)");
            Keep(now);
            return std::nullopt;
        }
        if (circle_pressed && counting) {
            Report("boot", "The player stopped the countdown (Circle)");
            counting = false;
            Loading::notice_countdown.store(0, std::memory_order_relaxed);
        }
        if (counting) {
            const auto left = std::chrono::ceil<std::chrono::seconds>(countdown_end - now).count();
            Loading::notice_countdown.store(static_cast<uint32_t>(std::max<long long>(left, 0)) + 1, std::memory_order_relaxed);
        }
        return std::nullopt;
    }

private:
    enum class State { watching, stuck, failed, done };
    // The reasons the loading screen words (loading_scene.glsl, hud.h Loading::notice_reason).
    enum Reason : uint32_t { kBreak = 1, kMemory = 2, kExit = 3, kFatal = 4, kCrash = 5 };

    static double Seconds(Clock::duration duration) { return std::chrono::duration<double>(duration).count(); }
    static long long ProcessCpuNs() {
        timespec time{};
        if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time) != 0) return -1;
        return static_cast<long long>(time.tv_sec) * 1'000'000'000 + time.tv_nsec;
    }
    static const char* Name(Place place) {
        return place == Place::library ? "the launcher's Library" :
               place == Place::ps5_home ? "the PS5's home screen (Tengu closes)" : "the launcher's Home";
    }
    // A kernel refusal for want of memory: out of resource (103), out of memory (104), limit
    // reached (132).
    static bool OutOfMemory(uint32_t result) { return BootWatch::OutOfMemory(result); }
    // A Result as the console's error screen writes it: 0xce01 is 2001-0103. 0: none.
    static uint32_t Code(uint32_t result) {
        return result == 0 ? 0 : (2000 + (result & 0x1ff)) << 16 | ((result >> 9) & 0x1fff);
    }
    static void ClearNotice() {
        Loading::notice.store(0, std::memory_order_relaxed);
        Loading::notice_reason.store(0, std::memory_order_relaxed);
        Loading::notice_code.store(0, std::memory_order_relaxed);
        Loading::notice_seconds.store(0, std::memory_order_relaxed);
        Loading::notice_countdown.store(0, std::memory_order_relaxed);
    }
    void StartCountdown(Clock::time_point now) {
        counting = true;
        countdown_end = now + kReturnAfter;
        Loading::notice_countdown.store(static_cast<uint32_t>(kReturnAfter.count()) + 1, std::memory_order_relaxed);
    }
    void Show(uint32_t notice, uint32_t reason, uint32_t code) const {
        Loading::notice_place.store(static_cast<uint32_t>(origin), std::memory_order_relaxed);
        Loading::notice_reason.store(reason, std::memory_order_relaxed);
        Loading::notice_code.store(code, std::memory_order_relaxed);
        Loading::notice_seconds.store(notice == 2 ? QuietSeconds(Clock::now()) : 0, std::memory_order_relaxed);
        Loading::notice.store(notice, std::memory_order_relaxed);
    }
    uint32_t QuietSeconds(Clock::time_point now) const {
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(now - last_progress).count());
    }
    // Whether the start moved since the last sample: the game's code ran (a guest core unpacking
    // data), the process worked well above its quietest (shaders being built), the game read a
    // file, a large file it waits for came further, or the loading steps moved.
    void Sample(Clock::time_point now) {
        const double wall = Seconds(now - last_sample);
        const long long cpu = ProcessCpuNs();
        last_busy = cpu >= 0 && last_cpu >= 0 && wall > 0 ? static_cast<uint32_t>((cpu - last_cpu) / 1e7 / wall) : 0;
        // The loading screen alone costs some CPU every second: a clock that does not move is not
        // read right, and is left out.
        if (cpu_clock && (cpu < 0 || cpu <= last_cpu)) {
            Report("boot", "The process CPU clock does not move: the stall check goes by the other signs");
            cpu_clock = false;
        }
        const uint64_t guest_ns = BootWatch::guest_run_ns.load(std::memory_order_relaxed);
        last_guest = wall > 0 ? static_cast<uint32_t>(static_cast<double>(guest_ns - last_guest_ns) / 1e7 / wall) : 0;
        const uint64_t reads = BootWatch::activity.load(std::memory_order_relaxed);
        const uint64_t prepares = BootWatch::prepare_moves.load(std::memory_order_relaxed);
        const uint32_t step = Loading::step.load(std::memory_order_relaxed);
        const uint32_t built = Loading::built.load(std::memory_order_relaxed);
        const bool host_work = cpu_clock && quietest != ~0u && last_busy >= quietest + static_cast<uint32_t>(StallCpuPercent());
        if (cpu_clock) quietest = std::min(quietest, last_busy);
        const bool moved = last_guest >= kGuestBusy || host_work || reads != last_reads ||
                           prepares != last_prepares || step != last_step ||
                           built != last_built;
        last_cpu = cpu;
        last_sample = now;
        last_guest_ns = guest_ns;
        last_reads = reads;
        last_prepares = prepares;
        last_step = step;
        last_built = built;
        if (!moved) {
            if (now - last_progress >= std::chrono::seconds(10) && now - last_quiet_report >= std::chrono::seconds(15)) {
                last_quiet_report = now;
                char line[240];
                std::snprintf(line, sizeof(line),
                              "Quiet for %.0f s: guest code %u%% of a core, process %u%% of a core (quietest %u%%), "
                              "%llu file reads so far",
                              Seconds(now - last_progress), last_guest, last_busy, quietest == ~0u ? 0u : quietest,
                              static_cast<unsigned long long>(reads));
                Report("boot", line);
            }
            return;
        }
        longest_quiet = std::max(longest_quiet, Seconds(now - last_progress));
        last_progress = now;
        if (state == State::stuck) {
            Report("boot", "The stalled start moves again: the question is withdrawn");
            state = State::watching;
            counting = false;
            ClearNotice();
        }
    }
    void Keep(Clock::time_point now) {
        longest_quiet = std::max(longest_quiet, Seconds(now - last_progress));
        last_progress = now;  // another full period before asking again
        state = State::watching;
        counting = false;
        ClearNotice();
    }
    // True when the game starts again with more memory instead (more_memory): nothing is shown.
    bool ShowFailure(const BootWatch::Failure& failure, Clock::time_point now) {
        const BootWatch::Refusal refused = BootWatch::LastRefused();
        uint32_t reason = kBreak, result = failure.result;
        std::string words = "it stopped with an error", tag = "svcBreak";
        switch (failure.kind) {
        case BootWatch::Kind::fatal:
            reason = kFatal, words = "it reported a fatal error", tag = "fatal:u";
            break;
        case BootWatch::Kind::exited:
            reason = kExit, words = "it closed itself while starting", tag = "ExitProcess";
            break;
        case BootWatch::Kind::crashed:
            reason = kCrash, words = "its code crashed", tag = failure.detail;
            break;
        default:
            break;
        }
        // A start that failed right after a memory request was refused ran out of memory.
        char request[64] = "";
        if (refused.request != nullptr) {
            std::snprintf(request, sizeof(request), "%s %#x", refused.request, refused.result);
            if (failure.kind != BootWatch::Kind::fatal && OutOfMemory(refused.result)) {
                reason = kMemory, words = "it ran out of memory", tag = request;
                if (result == 0) result = refused.result;
            }
        }
        const uint32_t code = Code(result);
        char code_text[16] = "";
        if (code != 0) std::snprintf(code_text, sizeof(code_text), "%04u-%04u", code >> 16, code & 0xffff);
        // The launcher shows it as it is (eden_services.cpp, kStartFailed).
        message = BootWatch::kStartFailed + words + " (" + tag + (code ? std::string(", error code ") + code_text : "") +
                  (Logs::On() ? "). Details are in stderr.log." : "). Turn on Settings > Diagnostics > Logs for details.");
        char line[640];
        std::snprintf(line, sizeof(line), "%.1f s after the start: %s; error code %s; last refused memory request: %s%s%s",
                      Seconds(now - start), failure.detail.c_str(), code ? code_text : "none",
                      refused.request ? request : "none", refused.request ? " for " : "",
                      refused.request ? (std::to_string(refused.size >> 20) + " MiB").c_str() : "");
        Report("boot failed", line);
        if (reason == kMemory && more_memory && more_memory(line)) {
            Report("boot failed", "The game ran out of memory: it starts again with a larger console memory size");
            return true;
        }
        Report("boot failed", (message + " Cross or 60 s leave for " + Name(origin) + ".").c_str());
        state = State::failed;
        // A button already down (from before the screen) counts only once released and pressed.
        StartCountdown(now);
        Show(1, reason, code);
        return false;
    }

    State state = State::done;
    Place origin = Place::home;
    Clock::time_point start{}, last_progress{}, last_sample{}, countdown_end{};
    bool counting = false;
    long long last_cpu = -1;
    bool cpu_clock = false;
    uint64_t last_reads = 0;
    uint64_t last_guest_ns = 0;
    uint64_t last_prepares = 0;
    uint32_t last_step = ~0u, last_built = ~0u, last_busy = 0, last_guest = 0, quietest = ~0u;
    Clock::time_point last_quiet_report{};
    double longest_quiet = 0;
    bool cross_held = true, circle_held = true, triangle_held = true, square_held = true;
    std::string message;
};
} // namespace Eden
