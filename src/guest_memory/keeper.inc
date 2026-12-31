// SPDX-License-Identifier: GPL-3.0-or-later
// keeper.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// What the keeper's thread does for the pool: a reserve of it kept (KeepPoolReserve), memory made ready before it is asked (ReclaimEarlyLook).
// Owns: the pool reserve's blocks, the early reclaim's state. Lock: none of the service's; one thread, the keeper's, changes these.
// Called by: ReserveKeeper (scan.inc), every 100 ms; PoolReserveGive gives the reserve back to a request.

// ---- The pool reserve's keeper (EglantinePS5) ----
// The keeper above kept 512 MiB free only on paper: without writes to the swap store (EDEN_SWAP_KEEPER=0) it found
// little that packs, and a racing game's pool had a largest free block of 2 MiB for most of an hour, until a course
// load (5-7 GB of the game's memory mapped again within 10 s) took the last of it and the app was ended from outside,
// twice (soakprobe3/4). With the keeper writing (soakprobe5) the app lived, at a cost in speed (a second hour of 97.35%,
// 18 frames over 100 ms). So the keeper now also holds a reserve, as blocks of its own (src/direct_memory.c, "The pool
// reserve"): EDEN_POOL_RESERVE_MIB (256; 0: none, at most 1024) of 2 MiB blocks, taken from what the pool has free
// above EDEN_POOL_FLOOR_MIB (32), which stays free in the pool for takers that ask the system without this file. Its
// blocks go to a refused allocation at once (the hard part, EDEN_POOL_RESERVE_HARD_MIB, 64, only to the app's own takers
// that have no fallback: thread stacks, the heap's and the JIT's pieces, the tables' slots) and to a request for memory
// before it packs or writes (PoolReserveGive). While it lacks blocks it is made up from what costs
// no write, cheapest first: the driver's granules no image is bound over (the trim, first step of every RecoverMemory),
// the heap's empty pieces (eden_heap_trim, every EDEN_POOL_HEAP_TRIM_S, 10 s, at most), the graphics caches' images idle
// a while (the replay reads eden_pool_pressure: vka_tex.c DM_VK_POOL_EVICT), slots nothing touches that pack (KeepFree
// below). Only when it is down to its hard part and an allocation was refused within 3 s does the keeper write slots
// nothing touches to the swap store, at most EDEN_POOL_LAST_RESORT_MIB (16; 0: never) a second, from its own thread.
std::size_t PoolReserveTarget() noexcept {
    return std::min<std::size_t>(EnvOr("EDEN_POOL_RESERVE_MIB", 256), 1024) / 2 * 2 << 20;
}
std::size_t PoolFloor() noexcept { return EnvOr("EDEN_POOL_FLOOR_MIB", 32) << 20; }
std::atomic<int> pool_pressure{0};          // 0: the reserve is full; 1: it lacks blocks; 2: it is down to its hard part
std::atomic<std::size_t> pool_lack{0};      // what it lacks (bytes)
std::atomic<std::uint64_t> pool_floor_given{0}, pool_heap_trims{0}, pool_heap_trimmed{0}, pool_last_resort_calls{0},
    pool_last_resort_bytes{0}, pool_pressure_changes{0};
// `free_pieces`: what the pool has free in 2 MiB pieces (in: as counted; out: after what the reserve took or gave);
// `held`: what the reserve holds afterwards. The keeper's thread only.
void KeepPoolReserve(std::size_t* free_pieces, std::size_t* held_out) noexcept {
#ifdef PS5_NATIVE
    const std::size_t target = PoolReserveTarget();
    if (&eden_pool_reserve_held == nullptr || &eden_pool_reserve_fill == nullptr || &eden_pool_reserve_give == nullptr) return;
    std::size_t held = eden_pool_reserve_held();
    if (target == 0) {
        // (Switched off while a session runs: what it holds goes back.)
        pool_reserve_hard.store(0, std::memory_order_relaxed);
        if (&eden_pool_reserve_set_hard != nullptr) eden_pool_reserve_set_hard(0);
        if (held != 0) *free_pieces += eden_pool_reserve_give(held, 0);
        pool_pressure.store(0, std::memory_order_relaxed);
        pool_lack.store(0, std::memory_order_relaxed);
        *held_out = 0;
        return;
    }
    const std::size_t hard = std::min(EnvOr("EDEN_POOL_RESERVE_HARD_MIB", 64) << 20, target);
    const std::size_t floor = PoolFloor();
    pool_reserve_hard.store(hard, std::memory_order_relaxed);
    if (&eden_pool_reserve_set_hard != nullptr) eden_pool_reserve_set_hard(hard);
    constexpr std::size_t FloorStep = std::size_t{4} << 20, FillStep = std::size_t{32} << 20;
    if (*free_pieces < floor && held > hard) {
        // The floor first, a little at a time: what takes it may be the system itself.
        const std::size_t given = eden_pool_reserve_give(std::min(floor - *free_pieces, FloorStep), hard);
        pool_floor_given.fetch_add(given, std::memory_order_relaxed);
        held -= std::min(held, given);
        *free_pieces += given;
    } else if (held < target && *free_pieces > floor + SparseSlot) {
        const std::size_t taken = eden_pool_reserve_fill(std::min({*free_pieces - floor, target - held, FillStep}));
        held += taken;
        *free_pieces -= std::min(*free_pieces, taken);
    }
    *held_out = held;
    const std::size_t lack = held < target ? target - held : 0;
    const int pressure = lack == 0 ? 0 : held < hard ? 2 : 1;
    pool_lack.store(lack, std::memory_order_relaxed);
    if (pool_pressure.exchange(pressure, std::memory_order_relaxed) != pressure) {
        // (The alive record: where the reserve stood when a process ended with no log.)
        if (pool_pressure_changes.fetch_add(1, std::memory_order_relaxed) < 100000 && &eden_alive_note != nullptr)
            eden_alive_note(5, "pool_reserve pressure held_mib", static_cast<unsigned long long>(pressure), held >> 20);
    }
    if (lack == 0) return;
    const std::uint64_t now = SwapNow();
    // The heap's empty pieces: no copy, no write.
    static std::uint64_t trimmed_at = 0;
    static const std::uint64_t trim_every = EnvOr("EDEN_POOL_HEAP_TRIM_S", 10) * 1'000'000'000ull;
    if (trim_every != 0 && &eden_heap_trim != nullptr && now - trimmed_at >= trim_every) {
        trimmed_at = now;
        pool_heap_trims.fetch_add(1, std::memory_order_relaxed);
        pool_heap_trimmed.fetch_add(eden_heap_trim(), std::memory_order_relaxed);
    }
    // The last resort: writes to the swap store, from this thread, a little at a time, and only while allocations are
    // being refused with the reserve down to its hard part.
    static std::uint64_t wrote_at = 0;
    static const std::size_t last_resort = EnvOr("EDEN_POOL_LAST_RESORT_MIB", 16) << 20;
    const unsigned long long refused_at = &eden_pool_reserve_refused_at != nullptr ? eden_pool_reserve_refused_at() : 0;
    if (last_resort != 0 && pressure == 2 && refused_at != 0 && now >= refused_at && now - refused_at < 3'000'000'000ull &&
        now - wrote_at >= 1'000'000'000ull && EnvOr("EDEN_SWAP_KEEPER", 0) == 0) {
        wrote_at = now;
        pool_last_resort_calls.fetch_add(1, std::memory_order_relaxed);
        pool_last_resort_bytes.fetch_add(RecoverMemory(std::min(lack, last_resort), false, true, 2), std::memory_order_relaxed);
    }
#else
    (void)free_pieces;
    *held_out = 0;
#endif
}
// The session ends: what the reserve holds goes back (ServiceStop, after the keeper's thread has stopped).
void PoolReserveStop() noexcept {
#ifdef PS5_NATIVE
    if (&eden_pool_reserve_give != nullptr && &eden_pool_reserve_held != nullptr) (void)eden_pool_reserve_give(eden_pool_reserve_held(), 0);
#endif
    pool_pressure.store(0, std::memory_order_relaxed);
    pool_lack.store(0, std::memory_order_relaxed);
    // (Memory made ready early, below: its keeper has stopped too, and the reserve its writes took from is gone.)
    reclaim_early_on.store(false, std::memory_order_relaxed);
    reclaim_effort.store(0, std::memory_order_relaxed);
    reclaim_want.store(0, std::memory_order_relaxed);
}
void ReclaimEarlyReport(const char* when) noexcept; // (EglantinePS5) below: memory made ready early
// One line with the scanner's (ServiceReport): what the reserve holds and did.
void PoolReserveReport(const char* when) noexcept {
#ifdef PS5_NATIVE
    if (&eden_pool_reserve_stats == nullptr) return;
    unsigned long long n[8] = {};
    eden_pool_reserve_stats(n);
    const unsigned long long refused_ms = n[7] != 0 && SwapNow() >= n[7] ? (SwapNow() - n[7]) / 1'000'000ull : 0;
    char line[512];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_POOL_RESERVE %s held=%lluMiB target=%zuMiB hard=%zuMiB floor=%zuMiB pressure=%d taken=%lluMiB to_requests=%lluMiB/%llu "
        "to_floor=%lluMiB to_refused=%lluMiB refused=%llu saved=%llu not_saved=%llu last_refused_ms_ago=%llu heap_trim=%lluMiB/%llu "
        "last_resort=%lluMiB/%llu\n", when, n[0] >> 20, PoolReserveTarget() >> 20,
        pool_reserve_hard.load(std::memory_order_relaxed) >> 20, PoolFloor() >> 20, pool_pressure.load(std::memory_order_relaxed),
        n[1] >> 20, (unsigned long long)(pool_reserve_request_bytes.load(std::memory_order_relaxed) >> 20),
        (unsigned long long)pool_reserve_requests.load(std::memory_order_relaxed),
        (unsigned long long)(pool_floor_given.load(std::memory_order_relaxed) >> 20), n[3] >> 20, n[4], n[5], n[6], refused_ms,
        (unsigned long long)(pool_heap_trimmed.load(std::memory_order_relaxed) >> 20),
        (unsigned long long)pool_heap_trims.load(std::memory_order_relaxed),
        (unsigned long long)(pool_last_resort_bytes.load(std::memory_order_relaxed) >> 20),
        (unsigned long long)pool_last_resort_calls.load(std::memory_order_relaxed));
    if (length > 0) Report(line);
    if (FrameKeepTarget() != 0) { // (there: requests the pool had enough for by the time they asked; short: that found too few and packed)
        const int length3 = std::snprintf(line, sizeof(line), "EDEN_POOL_FRAME %s held=%zuMiB target=%zuMiB given=%lluMiB to %llu requests, there already %llu, short %llu, to writes and the heap %llu\n",
            when, frame_keep_count.load(std::memory_order_relaxed) * (SparseSlot >> 20), FrameKeepTarget() * (SparseSlot >> 20),
            (unsigned long long)(frame_keep_given.load(std::memory_order_relaxed) >> 20), (unsigned long long)frame_keep_served.load(std::memory_order_relaxed),
            (unsigned long long)frame_keep_there.load(std::memory_order_relaxed), (unsigned long long)frame_keep_short.load(std::memory_order_relaxed),
            (unsigned long long)frame_keep_saved.load(std::memory_order_relaxed));
        if (length3 > 0) Report(line);
    }
    // (EglantinePS5) The write emergency (WaitForBlock): a soak reads `refused` (must stay 0) and how long writes waited.
    const int length2 = std::snprintf(line, sizeof(line),
        "EDEN_WRITE_EMERGENCY %s on=%d active=%d episodes=%llu waits_won=%llu refused=%llu won_after_2s=%llu wait_ms=%llu "
        "wait_max_ms=%llu hard_blocks=%llu rounds=%llu driver_trim=%lluMiB heap_trim=%lluMiB guest_reserve=%zuMiB write_floor=%zuMiB "
        "over_50ms=%llu over_250ms=%llu over_1s=%llu wait_recent_max_ms=%llu self_recovered=%lluMiB heap=%llu\n",
        when, WriteEmergencyOn() ? 1 : 0, WriteEmergencyOn() && WriteEmergencyNow() ? 1 : 0,
        (unsigned long long)emergency_episodes.load(std::memory_order_relaxed),
        (unsigned long long)memory_waits_won.load(std::memory_order_relaxed),
        (unsigned long long)memory_waits_lost.load(std::memory_order_relaxed),
        (unsigned long long)emergency_late_wins.load(std::memory_order_relaxed),
        (unsigned long long)(emergency_wait_ns.load(std::memory_order_relaxed) / 1'000'000ull),
        (unsigned long long)(emergency_wait_max_ns.load(std::memory_order_relaxed) / 1'000'000ull),
        (unsigned long long)emergency_hard_blocks.load(std::memory_order_relaxed),
        (unsigned long long)emergency_rounds.load(std::memory_order_relaxed),
        (unsigned long long)(emergency_driver_trimmed.load(std::memory_order_relaxed) >> 20),
        (unsigned long long)(emergency_heap_trimmed.load(std::memory_order_relaxed) >> 20),
        reserve_count.load(std::memory_order_relaxed) * (SparseSlot >> 20), WriteReserveBlocks() * (SparseSlot >> 20),
        (unsigned long long)emergency_waits_over[0].load(std::memory_order_relaxed),
        (unsigned long long)emergency_waits_over[1].load(std::memory_order_relaxed),
        (unsigned long long)emergency_waits_over[2].load(std::memory_order_relaxed),
        // (the longest since the last line)
        (unsigned long long)(emergency_wait_recent_max_ns.exchange(0, std::memory_order_relaxed) / 1'000'000ull),
        (unsigned long long)(emergency_self_recovered.load(std::memory_order_relaxed) >> 20),
        (unsigned long long)heap_emergencies.load(std::memory_order_relaxed));
    if (length2 > 0) Report(line);
    ReclaimEarlyReport(when);
#else
    (void)when;
#endif
}
// ---- Memory made ready early (EglantinePS5; EDEN_RECLAIM_EARLY, default 1; 0: off, all as before) ----
// What a taker can have at once is the pool's free 2 MiB pieces, the pool reserve and the guest's reserve: 384 MiB
// when both reserves are full. In a 4 h soak of a racing game (soak9) the host heap grew by 384 MiB, and those
// three together fell from 275 MiB (the mean of the first half hour logged) to 139-152 MiB in the last 90 minutes: the
// pool reserve stood at 64 MiB or less in 56% of the samples and at 0 in 15% (its target is 256), and the guest's
// reserve was under half in a third of the last samples. Not for want of work: the keeper had 63 GiB packed in 72,268
// calls and the driver's trim gave 39 GiB back, but of the 42 GiB the reserve took, 26 GiB went back out through the
// floor (the pool has under EDEN_POOL_FLOOR_MIB free at all times, so everything above the hard part leaves at
// 4 MiB a look) and 16 GiB to 9,094 refused allocations. Where it settles is set by when the renderer lets idle
// images go: after 55-110 s while the reserve lacks blocks, after 30-60 s once it is down to its hard part, and
// after 5-10 s only when a write already waits (pressure 3), which is too late for that write: a granule goes back
// RADV_PS5_TRIM_QUARANTINE_MS (10 s) after its last image went. So a burst (100-440 MiB of new slots and as many
// unpacks within 30 s) found the three empty: 49 write emergencies, 1 in the first 90 minutes and up to 14 a half
// hour at the end, and the driver's requests took 7.3 GiB out of the guest's reserve and the blocks kept for
// unpacking on their way (RecoverFast).
//
// So the keeper now holds what is ready between two marks, EDEN_RECLAIM_LOW_PCT (75) and EDEN_RECLAIM_HIGH_PCT (90) of
// those 384 MiB, by an effort (0-1000) it raises a little at each look (every 200 ms) under the low mark, faster
// under half of it, and lowers above the high mark: 0 to 1000 in about EDEN_RECLAIM_RAMP_S (30), back in twice that.
// Slow on purpose: what the effort lets go of comes back 10 s later. While the effort is not 0, cheapest first:
//   - the driver's granules no image is on go back at every look, a few at a time (DriverTrimSliced), up to
//     EDEN_RECLAIM_TRIM_STEP_MIB (32) a look;
//   - the renderer lets images in shared blocks go after fewer idle ticks, between its usual 55-110 s at effort 0
//     and DM_VK_POOL_EVICT_EARLY_IDLE (3600 ticks, 15-30 s) at 1000 (eden_pool_evict_effort; vka_tex.c), still at
//     most 64 MiB a look, on its own thread at the look it makes once a frame anyway;
//   - the rest is as before and takes what it finds: the heap's empty pieces, slots nothing touches that pack
//     (KeepFree), the last resort's writes.
// Nothing here runs on a thread of the game's but the few lines in WaitForBlock, and the keeper's part is a handful
// of loads and at most 4 trims of 8 MiB a look. The write emergency stays as it was, for what this does not prevent.
// EDEN_RECLAIM_EARLY line with the scanner's report.
// (reclaim_effort and what it goes by: declared with the write's part, before WaitForBlock.)
std::atomic<std::uint64_t> reclaim_starts{0}, reclaim_active_looks{0}, reclaim_trimmed{0}, reclaim_effort_max{0};
// `free_pieces`, `pool_reserve_held`: as KeepPoolReserve left them. The keeper's thread only.
void ReclaimEarlyLook(std::size_t free_pieces, std::size_t pool_reserve_held) noexcept {
#ifdef PS5_NATIVE
    // (Read each time, as the reserves' targets: a game's own defaults are set when it launches.)
    const std::size_t pool_target = PoolReserveTarget();
    const bool on = EnvOr("EDEN_RECLAIM_EARLY", 1) != 0 && pool_target != 0;
    reclaim_early_on.store(on, std::memory_order_relaxed);
    if (!on) {
        reclaim_effort.store(0, std::memory_order_relaxed);
        reclaim_want.store(0, std::memory_order_relaxed);
        return;
    }
    reclaim_write_keep.store(std::min(EnvOr("EDEN_RECLAIM_WRITE_KEEP_MIB", 32) << 20, pool_reserve_hard.load(std::memory_order_relaxed)),
                             std::memory_order_relaxed);
    const std::size_t goal = pool_target + ReserveTarget() * SparseSlot;
    const std::size_t low = goal / 100 * std::min<std::size_t>(EnvOr("EDEN_RECLAIM_LOW_PCT", 75), 100);
    const std::size_t high = std::max(low, goal / 100 * std::min<std::size_t>(EnvOr("EDEN_RECLAIM_HIGH_PCT", 90), 100));
    const std::size_t ready = free_pieces + pool_reserve_held + reserve_count.load(std::memory_order_relaxed) * SparseSlot;
    // (5 looks a second.)
    const unsigned up = static_cast<unsigned>(std::max<std::size_t>(1, 200 / std::max<std::size_t>(EnvOr("EDEN_RECLAIM_RAMP_S", 30), 1)));
    const unsigned before = reclaim_effort.load(std::memory_order_relaxed);
    unsigned effort = before;
    if (ready < low) effort = std::min(1000u, effort + (ready < low / 2 ? 3 * up : up));
    else if (ready >= high) effort -= std::min(effort, std::max(1u, up / 2));
    reclaim_ready.store(ready, std::memory_order_relaxed);
    reclaim_low.store(low, std::memory_order_relaxed);
    reclaim_high.store(high, std::memory_order_relaxed);
    reclaim_want.store(effort != 0 && ready < high ? high - ready : 0, std::memory_order_relaxed);
    reclaim_effort.store(effort, std::memory_order_relaxed);
    if (effort == 0) return;
    if (before == 0) reclaim_starts.fetch_add(1, std::memory_order_relaxed);
    reclaim_active_looks.fetch_add(1, std::memory_order_relaxed);
    if (effort > reclaim_effort_max.load(std::memory_order_relaxed)) reclaim_effort_max.store(effort, std::memory_order_relaxed);
    if (ready >= high) return;
    static const std::size_t step = EnvOr("EDEN_RECLAIM_TRIM_STEP_MIB", 32) << 20;
    reclaim_trimmed.fetch_add(DriverTrimSliced(std::min(high - ready, step)), std::memory_order_relaxed);
#else
    (void)free_pieces;
    (void)pool_reserve_held;
#endif
}
// One line with the scanner's (PoolReserveReport). effort: now and the most since the last line; ready: the pool's
// free pieces, the pool reserve and the guest's reserve together, between low and high when it works; write_blocks:
// writes that took a block of the pool reserve instead of waiting (write_lost: blocks another taker had first).
// (EDEN_SWAP_COUNT_HELD, HeldSuffices below: times the keeper would have written and asked, times it did not, the most held at one)
std::atomic<std::uint64_t> held_asked{0}, held_put_off{0}, held_most{0};
void ReclaimEarlyReport(const char* when) noexcept {
#ifdef PS5_NATIVE
    char held_line[200];
    const int held_length = std::snprintf(held_line, sizeof(held_line), "EDEN_SWAP_HELD %s on=%d asked=%llu put_off=%llu held_most=%lluMiB\n", when,
        EnvOr("EDEN_SWAP_COUNT_HELD", 1) != 0 ? 1 : 0, (unsigned long long)held_asked.load(std::memory_order_relaxed),
        (unsigned long long)held_put_off.load(std::memory_order_relaxed), (unsigned long long)(held_most.exchange(0, std::memory_order_relaxed) >> 20));
    if (held_length > 0) Report(held_line);
    char line[400];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_RECLAIM_EARLY %s on=%d effort=%u effort_max=%llu ready=%zuMiB low=%zuMiB high=%zuMiB starts=%llu active_s=%llu "
        "trim=%lluMiB trim_slices=%llu trim_slice_max_us=%llu write_blocks=%llu write_lost=%llu write_keep=%zuMiB\n",
        when, reclaim_early_on.load(std::memory_order_relaxed) ? 1 : 0, reclaim_effort.load(std::memory_order_relaxed),
        (unsigned long long)reclaim_effort_max.exchange(0, std::memory_order_relaxed),
        reclaim_ready.load(std::memory_order_relaxed) >> 20, reclaim_low.load(std::memory_order_relaxed) >> 20,
        reclaim_high.load(std::memory_order_relaxed) >> 20, (unsigned long long)reclaim_starts.load(std::memory_order_relaxed),
        (unsigned long long)(reclaim_active_looks.load(std::memory_order_relaxed) / 5),
        (unsigned long long)(reclaim_trimmed.load(std::memory_order_relaxed) >> 20),
        (unsigned long long)reclaim_trim_slices.load(std::memory_order_relaxed),
        (unsigned long long)(reclaim_trim_slice_max_ns.exchange(0, std::memory_order_relaxed) / 1000),
        (unsigned long long)reclaim_write_blocks.load(std::memory_order_relaxed),
        (unsigned long long)reclaim_write_lost.load(std::memory_order_relaxed), reclaim_write_keep.load(std::memory_order_relaxed) >> 20);
    if (length > 0) Report(line);
#else
    (void)when;
#endif
}
#ifdef PS5_NATIVE
} // namespace
extern "C" [[gnu::weak]] void vka_worker_wake(void); // (video_core/nvn_direct/.../vka_worker.c; absent without that renderer)
namespace {
#endif
// (EglantinePS5) The keeper's round while a write of the guest's memory waits for a block (ReserveKeeper, every 10 ms):
// what the driver holds with no image over it and the heap's empty pieces go back to the pool, and the guest's reserve
// takes from the pool at once, whatever was given out of it a moment ago (the hold is for the heap's takers: the write
// comes first now). The waiting write's handler finds its block there (ReserveBlock).
void WriteEmergencyRound() noexcept {
#ifdef PS5_NATIVE
    emergency_rounds.fetch_add(1, std::memory_order_relaxed);
    // (the driver's freed buffers whose hold is over first: ReserveKeeper, and here every round)
    if (&eden_radv_private_radv_ps5_eden_retired_release != nullptr) (void)eden_radv_private_radv_ps5_eden_retired_release();
    if (&eden_radv_private_radv_ps5_eden_trim != nullptr)
        emergency_driver_trimmed.fetch_add(eden_radv_private_radv_ps5_eden_trim(std::uint64_t{64} << 20), std::memory_order_relaxed);
    static std::uint64_t heap_at = 0; // the keeper's thread only
    const std::uint64_t now = SwapNow();
    if (&eden_heap_trim != nullptr && now - heap_at >= 500'000'000ull) {
        heap_at = now;
        emergency_heap_trimmed.fetch_add(eden_heap_trim(), std::memory_order_relaxed);
    }
    reserve_hold_ns.store(0, std::memory_order_relaxed);
    FillReserve(std::max<std::size_t>(WriteReserveBlocks(), 2 * memory_waiters.load(std::memory_order_relaxed) + 2));
    // The NVN direct renderer's replay thread looks for idle images now, with or without a submission to replay
    // (vka_worker.c; it reads eden_pool_pressure, 3 meanwhile).
    if (&vka_worker_wake != nullptr) vka_worker_wake();
#endif
}
