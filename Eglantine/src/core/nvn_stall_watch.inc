// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Part of nvn_hook.cpp: threads that watch a game which stands still.

// EDEN_NVN_STALL_WATCH=1: when presents stop for 5 s, which guest threads are inside an NVN call
// (and for how long), then every application thread's state and backtrace (nx2_thread_stats).
// A stall leaves nothing in the log otherwise: the game's threads run on fibers, which the
// port's hang report does not see.
const bool g_stall_watch = [] {
    const char* value = std::getenv("EDEN_NVN_STALL_WATCH");
    return value != nullptr && value[0] == '1';
}();
struct CallMark {
    std::atomic<int> front{-1};
    std::atomic<s64> since{0};
};
std::array<CallMark, 64> g_call_marks;
std::atomic<s64> g_last_present_ns{0};
std::atomic<u64> g_last_present{0};
s64 WatchNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
struct CallScope {
    explicit CallScope(int front) {
        if (!g_stall_watch) {
            return;
        }
        for (auto& candidate : g_call_marks) {
            int free_mark = -1;
            if (candidate.front.compare_exchange_strong(free_mark, front, std::memory_order_acq_rel)) {
                candidate.since.store(WatchNow(), std::memory_order_release);
                mark = &candidate;
                return;
            }
        }
    }
    ~CallScope() {
        if (mark != nullptr) {
            mark->since.store(0, std::memory_order_release);
            mark->front.store(-1, std::memory_order_release);
        }
    }
    CallMark* mark{};
};
// Presents that go on with next to nothing in them: a game that waits for something that never comes shows black at full
// speed, and nothing else in the log says so. EDEN_NVN_BLANK_WATCH=<seconds> (30; 0: off): after that long under 30 draws a
// frame, in a game that had drawn over 300, every application thread's state and backtrace, three times at most, and a closer look at
// those that compute without end (nx2_loop_probe.h).
const int g_blank_watch = [] {
    const char* value = std::getenv("EDEN_NVN_BLANK_WATCH");
    return value != nullptr ? std::atoi(value) : 30;
}();
struct BlankWatch {
    u64 draws{}, present{};
    int quiet{}, reports{};
    bool drew{};
    /// Once a second. True when the stacks are due.
    bool Look(u64 draws_now, u64 present_now) {
        const u64 frames = present_now - present;
        const u64 each = frames != 0 ? (draws_now - draws) / frames : 0;
        draws = draws_now;
        present = present_now;
        if (frames == 0) return false; // (no presents: the stall watch's case)
        drew = drew || each > 300;
        quiet = drew && each < 30 ? quiet + 1 : 0;
        if (quiet < g_blank_watch || quiet % 10 != 0 || reports >= 3) return false;
        ++reports;
        return true;
    }
};
void StallWatchPresent(Core::System& system, u64 present) {
    Kernel::GapNotes::Presents(Kernel::GetCurrentThread(system.Kernel())); // (the hitch lines: gap_notes.h)
    if (!g_stall_watch && g_blank_watch <= 0) {
        return;
    }
    g_last_present.store(present, std::memory_order_relaxed);
    g_last_present_ns.store(WatchNow(), std::memory_order_release);
    static std::once_flag started;
    std::call_once(started, [&system] {
        std::thread([&system] {
            // (Made from an emulated core: not at its priority, nor on its CPU.)
            Common::SetCurrentThreadName("nvn-watch");
            Common::SetCurrentThreadPriority(Common::ThreadPriority::Normal);
            int reports = 0;
            s64 last_report = 0;
            BlankWatch blank;
            while (reports < 6) {
                std::this_thread::sleep_for(std::chrono::seconds{1});
#ifdef LICHII_NVN_DIRECT
                if (g_blank_watch > 0 && blank.Look(nvn_direct_draw_count(), g_last_present.load(std::memory_order_relaxed))) {
                    LOG_WARNING(Core, "NVN direct blank watch: under 30 draws a frame for {} s, present #{}", blank.quiet, blank.present);
                    Kernel::Nx2ThreadStats::DumpStacks(system.Kernel(), system.ApplicationProcess());
                    Kernel::Nx2LoopProbe::Run(system.Kernel(), system.ApplicationProcess());
                }
#endif
                if (!g_stall_watch) continue;
                const s64 now = WatchNow();
                const s64 quiet = now - g_last_present_ns.load(std::memory_order_acquire);
                if (quiet < 5'000'000'000LL || now - last_report < 15'000'000'000LL) {
                    continue;
                }
                last_report = now;
                ++reports;
                LOG_WARNING(Core, "NVN direct stall watch: no present for {:.1f} s after #{}",
                            static_cast<double>(quiet) / 1e9, g_last_present.load(std::memory_order_relaxed));
#ifdef LICHII_NVN_DIRECT
                for (auto& mark : g_call_marks) {
                    const int front = mark.front.load(std::memory_order_acquire);
                    const s64 since = mark.since.load(std::memory_order_acquire);
                    if (front >= 0 && since != 0) {
                        LOG_WARNING(Core, "NVN direct stall watch: a thread is in {} for {:.3f} s",
                                    nvn_direct_name(front), static_cast<double>(now - since) / 1e9);
                    }
                }
#endif
                Kernel::Nx2ThreadStats::DumpStacks(system.Kernel(), system.ApplicationProcess());
            }
        }).detach();
    });
}
