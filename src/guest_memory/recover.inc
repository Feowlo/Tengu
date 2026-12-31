// SPDX-License-Identifier: GPL-3.0-or-later
// recover.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// RecoverMemory: memory for an allocation that failed. The driver's trim, the blocks kept idle, then slots packed or sent to the swap store.
// Owns: the time a request may take (EDEN_RECOVER_MS), requests that found nothing (EDEN_RECOVER_DRY_MS), what the pool had when last counted.
// Lock: pack_mutex, waited for by a renderer's request, only tried for the heap's; let go while the store writes (EDEN_PACK_APART).
// Called by: eden_memory_recover and _try (requests.inc), a guest write without a block (fault.inc), the keeper (KeepFree, ahead.inc).

// ---- (EglantinePS5) The time a request for memory may take ----
// EDEN_RECOVER_MS (1500; 0: no limit, as before) and 10 ms for each MiB asked: a renderer's or driver's request after a failed
// allocation (eden_memory_recover). When it is up, no further slot is packed or written for it and its allocation fails: the draw
// is left out or the texture made at a later frame. That is what the wait is weighed against: the thread that asks records the
// frames. EDEN_RECOVER_TRY_MS (4000; 0: none) for the heap's and the guest's writes, whose failure ends the game.
// EDEN_RECOVER_WINDOW_MS (3000; 0: none): requests that got less than they asked for may take so much together in 10 s; after
// that they get only what costs nothing (the driver's trim and the blocks kept), so many failing allocations of one frame do not add up.
std::uint64_t RecoverLimitNs(std::size_t bytes, bool wait) noexcept {
    static const std::uint64_t most = EnvOr("EDEN_RECOVER_MS", 1500) * 1'000'000ull;
    static const std::uint64_t most_try = EnvOr("EDEN_RECOVER_TRY_MS", 4000) * 1'000'000ull;
    if (!wait) return most_try;
    return most == 0 ? 0 : most + (std::uint64_t{bytes} >> 20) * 10'000'000ull;
}
// (EglantinePS5) The requests for memory under way, for the watchdog's report (eden_memory_waits): who, as what, at what, since when. Written by the
// requester alone, read without a lock (a line of it may be a moment old). More than there is room for: not listed.
struct RequestNote {
    std::atomic<unsigned long long> thread{0};
    std::atomic<std::uint64_t> since{0}, bytes{0};
    std::atomic<const char*> as{""}, at{""};
};
RequestNote request_notes[16];
class RequestNoted {
public:
    RequestNoted(const char* as, std::size_t bytes) noexcept {
        for (RequestNote& note : request_notes) {
            unsigned long long none = 0;
            if (!note.thread.compare_exchange_strong(none, (unsigned long long)pthread_self(), std::memory_order_acq_rel)) continue;
            note_ = &note;
            note.as.store(as, std::memory_order_relaxed);
            note.bytes.store(bytes, std::memory_order_relaxed);
            At("the driver's trim");
            return;
        }
    }
    ~RequestNoted() { if (note_ != nullptr) note_->thread.store(0, std::memory_order_release); }
    RequestNoted(const RequestNoted&) = delete;
    RequestNoted& operator=(const RequestNoted&) = delete;
    void At(const char* what) noexcept {
        if (note_ == nullptr) return;
        note_->at.store(what, std::memory_order_relaxed);
        note_->since.store(SwapNow(), std::memory_order_relaxed);
    }
private:
    RequestNote* note_ = nullptr;
};
std::atomic<std::uint64_t> recover_window_start{0}, recover_window_spent{0}, recover_timeouts{0}, recover_window_refused{0};
bool RecoverWindowUsedUp() noexcept {
    static const std::uint64_t most = EnvOr("EDEN_RECOVER_WINDOW_MS", 3000) * 1'000'000ull;
    if (most == 0) return false;
    const std::uint64_t now = SwapNow();
    std::uint64_t start = recover_window_start.load(std::memory_order_relaxed);
    if (now - start >= 10'000'000'000ull && recover_window_start.compare_exchange_strong(start, now, std::memory_order_relaxed))
        recover_window_spent.store(0, std::memory_order_relaxed);
    return recover_window_spent.load(std::memory_order_relaxed) >= most;
}
// (EglantinePS5, EDEN_RECOVER_DRY_MS, default 0: off; headless/main.cpp sets 250 for a sports game) A request that went through every
// slot and packed nothing: for that long the next ones do not look again. They take what costs nothing (the driver's trim, the pool reserve, the blocks
// kept idle) and are told the rest is not there. In run 381 the tennis match's load asked 1,524 times for its images and once or more for each
// of 1,327 packed slots read, ~10 ms each to go through the same 187-189 slots that do not compress, with the swap store full: most of 27.7 s.
// What makes a slot packable (idle for some seconds) or gives the store room takes longer than this.
std::atomic<std::uint64_t> recover_dry_until{0}, recover_dry_skipped{0};
std::uint64_t RecoverDryNs() noexcept { return EnvOr("EDEN_RECOVER_DRY_MS", 0) * 1'000'000ull; } // (read each time: a title's own setting)
bool RecoverDry() noexcept {
    const std::uint64_t until = recover_dry_until.load(std::memory_order_relaxed);
    if (until == 0 || SwapNow() >= until || RecoverDryNs() == 0) return false;
    recover_dry_skipped.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// Its line, 10 s apart at least and only when requests were answered so since (the keeper's thread).
[[maybe_unused]] void RecoverDryReport() noexcept {
    static std::uint64_t last_ns = 0, told = 0;
    const std::uint64_t skipped = recover_dry_skipped.load(std::memory_order_relaxed), now = SwapNow();
    if (skipped == told || now - last_ns < 10'000'000'000ull) return;
    char line[160];
    const int length = std::snprintf(line, sizeof(line), "EDEN_RECOVER_DRY_MS: %llu requests answered without another look through the slots (%llu so far)\n",
                                     (unsigned long long)(skipped - told), (unsigned long long)skipped);
    last_ns = now;
    told = skipped;
    if (length > 0) Report(line);
}
constexpr unsigned RecoverSlotBits = 23;      // a slot's number in an entry of recover_order
constexpr std::size_t LargeRequest = std::size_t{64} << 20; // see RecoverMemory
constexpr std::uint32_t KeeperColdSeconds = 60; // see RecoverMemory
// `driver`: the driver may be asked to trim (not from a fault handler: the thread may be in the driver).
// `keeper`: the keeper's own call (KeepFree): no memory was refused yet; it never waits for the lock,
// takes nothing from the blocks kept for the guest, and prints nothing. 1: it only packs; 2: it may
// write to the swap store too.
// (EglantinePS5, EDEN_RECOVER_PROBE, default 0; 1: as before) A renderer's or driver's request does not look for more Idle slots itself: every slot
// unwritten for a while has its window regions voided and its access taken, up to 4,096 of them, and none of those may be taken before it has been Idle for
// UrgentIdleSeconds, so the request that waits for it gets nothing from it. The first request of a second took 152 ms in run 395 and 186 ms in run 396 (64 MiB
// each, on the replay thread, in the frame that makes 12,000 textures), the ones after it in that second 5 to 12 ms for as much. The keeper does it (KeepFree, five
// times a second), and lets the lock go when a request waits for it.
std::atomic<bool> probe_wanted{false};
// (EDEN_PACK_APART) All that eden_memory_recover's caller asked for (RecoverMemory is asked for what is left of it), and whether the pool has it.
thread_local std::size_t recover_whole = 0;
thread_local std::uint64_t recover_frame_spent = 0, recover_frame_last = 0; // (EDEN_RECOVER_FRAME_MS) ns of this thread's requests in a row, when the last ended
thread_local bool recover_enough = false;
// Has the pool as much free as this renderer's request asked for in all? Then nothing need be packed or waited for: its allocation is tried again.
// Not twice within a second on one thread: an allocation that failed all the same needs something else.
bool PoolHasIt() noexcept {
    static thread_local std::uint64_t last_ns = 0;
    const std::uint64_t now = SwapNow();
    if (recover_whole == 0 || (last_ns != 0 && now - last_ns < 1'000'000'000ull) || PoolFreePieces() < recover_whole) return false;
    last_ns = now;
    recover_enough = true;
    return true;
}
std::size_t RecoverMemory(std::size_t bytes, bool wait, bool driver = true, int keeper = 0) noexcept {
#ifdef PS5_NATIVE
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    const std::uint64_t limit_ns = keeper ? 0 : RecoverLimitNs(bytes, wait); // (EglantinePS5)
    const std::uint64_t began_ns = SwapNow(), end_ns = limit_ns != 0 ? began_ns + limit_ns : 0;
    RequestNoted note{keeper ? "the keeper" : !driver ? "a guest write" : wait ? "the renderer" : "the heap", bytes};
    // Device memory no resource uses goes back first: it costs nothing later (packing makes the
    // guest fault its data back).
    std::size_t trimmed = 0;
    if (driver && &eden_radv_private_radv_ps5_eden_trim != nullptr)
        trimmed = keeper ? DriverTrimSliced(bytes) // (EglantinePS5: the keeper's, in slices)
                         : static_cast<std::size_t>(eden_radv_private_radv_ps5_eden_trim(bytes));
    if (trimmed >= bytes) return trimmed;
    bytes -= trimmed;
    // (EglantinePS5) The pool reserve's blocks above its hard part next (not for the keeper, which fills it).
    if (!keeper) {
        const std::size_t given = PoolReserveGive(bytes);
        trimmed += given;
        if (given >= bytes) return trimmed;
        bytes -= given;
    }
    if (range == nullptr || !PackEnabled() || pack_refused.load(std::memory_order_relaxed) || holding_pack)
        return trimmed + (keeper ? 0 : GiveBackIdleBlocks(bytes, !driver, driver && wait));
    // (EglantinePS5; not the heap's, whose failure ends the game: it looks each time)
    if (!keeper && (wait || !driver) && RecoverDry()) return trimmed + GiveBackIdleBlocks(bytes, !driver, driver && wait);
    std::unique_lock pack_lock{pack_mutex, std::defer_lock};
    note.At("waiting for the packing lock");
    if (keeper) {
        // (EglantinePS5: not while a request waits for the lock, PackYield)
        if (pack_waiters.load(std::memory_order_acquire) != 0 || !pack_lock.try_lock()) return trimmed; // a pass or a request is at it: again in 200 ms
    } else if (wait) {
        // (EglantinePS5: counted while it waits, so the scanner's pass lets the lock go at its next slot: PackYield)
        const bool looks = PackApartOn();
        const std::uint64_t wait_ns = SwapNow();
        pack_waiters.fetch_add(1, std::memory_order_acq_rel);
        if (looks) pack_draw_waiters.fetch_add(1, std::memory_order_acq_rel);
        const auto waited = [&]() noexcept {
            pack_waiters.fetch_sub(1, std::memory_order_acq_rel);
            if (!looks) return;
            pack_draw_waiters.fetch_sub(1, std::memory_order_acq_rel);
            const std::uint64_t took = SwapNow() - wait_ns;
            for (std::uint64_t most = apart_draw_wait_max_ns.load(std::memory_order_relaxed);
                 took > most && !apart_draw_wait_max_ns.compare_exchange_weak(most, took, std::memory_order_relaxed);) {
            }
        };
        if (end_ns == 0 && !looks) {
            pack_lock.lock();
        } else {
            std::uint64_t look_ns = 0;
            while (!pack_lock.try_lock()) { // (EglantinePS5: no longer than the request may take)
                // (EDEN_PACK_APART) What the pool has free by now is as good as what packing would bring: looked at every 4 ms.
                if (looks && SwapNow() >= look_ns) {
                    if (PoolHasIt()) {
                        waited();
                        apart_pool_later.fetch_add(1, std::memory_order_relaxed);
                        return trimmed;
                    }
                    look_ns = SwapNow() + 4'000'000ull;
                }
                if (end_ns == 0) {
                    const timespec pause{0, 200'000};
                    nanosleep(&pause, nullptr);
                    continue;
                }
                if (SwapNow() >= end_ns) {
                    waited();
                    recover_timeouts.fetch_add(1, std::memory_order_relaxed);
                    return trimmed + GiveBackIdleBlocks(bytes, !driver, driver);
                }
                const timespec pause{0, 200'000};
                nanosleep(&pause, nullptr);
            }
        }
        waited();
    } else {
        // The heap and the fault handlers: never a wait without end (whoever packs may be waiting for
        // the heap's lock), but up to half a second: a pass writing to the swap store holds the lock
        // that long, and the heap's growth that found it taken got nothing back and failed
        // (std::bad_alloc ended a racing game session with 1.3 GB of the budget unused).
        pack_waiters.fetch_add(1, std::memory_order_acq_rel);
        for (unsigned tries = 0; !pack_lock.try_lock(); ++tries) {
            if (tries == 500) {
                pack_waiters.fetch_sub(1, std::memory_order_acq_rel);
                return trimmed + GiveBackIdleBlocks(bytes, !driver);
            }
            const timespec pause{0, 1'000'000};
            nanosleep(&pause, nullptr);
        }
        pack_waiters.fetch_sub(1, std::memory_order_acq_rel);
    }
    holding_pack = true;
    const std::uint64_t locked_ns = SwapNow(); // (EglantinePS5: the line's parts)
    std::uint64_t probed_ns = 0;
    const bool apart = PackApartOn() && !keeper, draws = driver && wait; // (EDEN_PACK_APART)
    unsigned aways = 0, yielded = 0; // (times the lock was let go: for a write of the store, for a renderer's request)
    const auto take = [&]() noexcept { // (pack_mutex held: what it says of its holder)
        holding_pack = true;
        note.At("packing, with the packing lock");
        pack_held_thread.store((unsigned long long)pthread_self(), std::memory_order_relaxed);
        recover_end_ns = end_ns;
        swap_send_apart = apart && !draws && swap_writer_up.load(std::memory_order_acquire);
        pack_gives_way = apart && !draws && yielded < 8; // (a request of the heap's or a guest write's has its own limit of time)
        swap_only_unread = apart && draws;
        packing_for_keeper = keeper != 0; // (EDEN_POOL_FRAME_MIB)
        pack_held_by.store(keeper ? "the keeper" : wait ? "a renderer's request" : "a heap's or guest write's request", std::memory_order_relaxed);
        pack_held_bytes.store(bytes, std::memory_order_relaxed);
        pack_held_since.store(SwapNow(), std::memory_order_release);
    };
    const auto let_go = [&]() noexcept { // (before pack_mutex is unlocked)
        holding_pack = false;
        recover_end_ns = 0;
        swap_send_apart = pack_gives_way = swap_only_unread = packing_for_keeper = false;
        pack_held_since.store(0, std::memory_order_relaxed);
    };
    take();
    struct Held {
        const std::unique_lock<std::mutex>& lock;
        const decltype(let_go)& go;
        ~Held() { if (lock.owns_lock()) go(); } // (not while another has it: `away` failed)
    } held{pack_lock, let_go};
    // (A game's end clears service_range and then takes this lock once, before the range's tables
    // go: ServiceStop. A request that was on its way here finds that out now.)
    if (service_range.load(std::memory_order_acquire) != range) return trimmed;
    if (packed_slots.load(std::memory_order_acquire) == nullptr || cold_since.empty() ||
        recover_order.capacity() < cold_since.size() || cold_since.size() >> RecoverSlotBits != 0)
        return trimmed + (keeper ? 0 : GiveBackIdleBlocks(bytes, !driver));
    // What is asked for is all the taker needs, and the pool may have part of it: the driver asks
    // for the whole 560 MiB of one image and 16 more (a texture array of a racing game's, at a
    // track's load), again at each of its tries, and 574 MiB of the guest's memory gave their
    // blocks up each time, up to 250 MiB of them by way of the swap store, whatever the pool had
    // free. Only what the pool lacks is taken now (and no less than LargeRequest, for the takers
    // that come in between).
    if (apart && draws && PoolHasIt()) {
        apart_pool_had.fetch_add(1, std::memory_order_relaxed);
        return trimmed;
    }
    const std::size_t pool_free = driver && !keeper ? PoolFreePieces() : 0;
    const std::size_t asked = bytes;
    if (bytes > LargeRequest && pool_free != 0 && pool_free < bytes) bytes = std::max(bytes - pool_free, LargeRequest);
    // (EDEN_PACK_APART) A renderer's smaller request too packs what the pool lacks of all it asked for, no more. (Callers ask for 16 MiB over their need.)
    else if (apart && draws && recover_whole > pool_free) bytes = std::min(bytes, recover_whole - pool_free);
    // Only slots nothing touches are taken: Idle for UrgentIdleSeconds or more, the longest idle
    // first. It used to take Own slots unwritten for 10 s as well, and when those ran out, for 3 s.
    // Unwritten is not unread: at a race start of a racing game such slots were the game's own
    // working memory. Its threads faulted them back in at once (20,000 unpacks in two minutes, each
    // needing a block that the next request took from another such slot), the game held 2.4 GB of
    // the 4.4 GB it uses, and frames took three times as long for the rest of the race. A request
    // that finds no such slot now gets nothing, and its allocation waits or fails.
    // (A slot's state may change while this runs: PackSlot looks at it again under the slot's lock.)
    std::uint32_t now = ColdNow();
    const bool idle_mode = IdleEnabled() && idle_since != nullptr;
    const auto list_slots = [&]() noexcept { // (again after the lock was another's: EDEN_PACK_APART)
    now = ColdNow();
    recover_order.clear();
    if (idle_mode) {
        // (The keeper, with no allocation failed yet, takes what the scanner's own passes would.)
        const std::size_t idle_for = !keeper ? UrgentIdleSeconds() : IdleSeconds();
        for (std::size_t slot = 0; slot < cold_since.size(); ++slot)
            if (SlotState(*range, slot) == SlotIdle && now - idle_since[slot] >= idle_for && !(keeper && AheadComing(slot)))
                recover_order.push_back(slot);
        // Slots the swap store already has first (giving their blocks up writes nothing). Then those
        // that were never written again after a while unwritten, before memory the game reuses
        // (swap_rewritten), and of each kind the longest unwritten first. The order is fixed here,
        // from what the slots are now (fault handlers change them while this runs): each entry
        // carries its place, then the slot.
        // (EglantinePS5, EDEN_SWAP_GPU_KEEP: the renderer's storage after the other slots of each kind; bit 62, so the times a
        // slot was rewritten count up to 127 here)
        PackedSlot* const in_file = packed_slots.load(std::memory_order_acquire);
        for (std::size_t& entry : recover_order) {
            const std::size_t slot = entry;
            entry = (in_file[slot].swap == 0 ? std::size_t{1} << 63 : 0) | (GpuSourceRecent(slot, now) ? std::size_t{1} << 62 : 0) |
                    std::size_t{std::min(Rewritten(slot), 127u)} << 55 | std::size_t{cold_since[slot]} << RecoverSlotBits | slot;
            // (EglantinePS5: storage the running list's reader comes to, last of all: packed now, it would be unpacked again within the frame. Not for the keeper: above)
            if (AheadComing(slot)) entry |= std::size_t{0x1FF} << 55;
        }
        std::sort(recover_order.begin(), recover_order.end());
        for (std::size_t& entry : recover_order) entry &= (std::size_t{1} << RecoverSlotBits) - 1;
    } else {
        // Without Idle slots (EDEN_CRAM_IDLE=0), as before them: Own slots unwritten for 10 s.
        for (std::size_t slot = 0; slot < cold_since.size(); ++slot)
            if (SlotState(*range, slot) == SlotOwn && now - cold_since[slot] >= 10) recover_order.push_back(slot);
        std::sort(recover_order.begin(), recover_order.end(), [](std::size_t a, std::size_t b) { return cold_since[a] < cold_since[b]; });
    }
    };
    list_slots();
    if (idle_mode) {
        // More of them for the requests that follow: every slot unwritten for a while is probed now
        // (once a second at most), not at the scanner's next pass.
        static std::uint32_t probed_at = 0;
        static const bool probe_too = EnvOr("EDEN_RECOVER_PROBE", 0) != 0;
        if (probed_at != now && !probe_too && driver && wait && !keeper) {
            probe_wanted.store(true, std::memory_order_relaxed); // (the keeper's next look)
        } else if (probed_at != now) {
            probed_at = now;
            probe_wanted.store(false, std::memory_order_relaxed);
            const std::uint64_t probe_at = SwapNow();
            std::size_t made = 0;
            for (std::size_t slot = 0; slot < cold_since.size() && made < 4 * IdlePerPass; ++slot) {
                if (keeper && !probe_too && pack_waiters.load(std::memory_order_acquire) != 0) { // (a request waits for the lock: the rest at a later look)
                    probe_wanted.store(true, std::memory_order_relaxed);
                    break;
                }
                made += ProbeSlot(*range, slot, now);
            }
            probed_ns = SwapNow() - probe_at;
        }
    }
    // A load can take the pool from comfortable to empty between two scanner passes: the swap store
    // is made ready here then (the driver's call: a thread that may allocate and print).
    if (driver && (wait || keeper) && idle_mode) (void)SwapStart();
    // Four steps, each only if the ones before did not give enough:
    //   0. What costs no write: slots that compress go to the packed store, and slots whose bytes
    //      the swap store holds (all of them: found by their contents) give their blocks up.
    //   1. Slots that were never written again after a while unwritten (swap_rewritten) go to the
    //      swap store with what it lacks of them written, the longest unwritten first.
    //   2. The blocks the service keeps idle go back (GiveBackIdleBlocks).
    //   3. For a request that would otherwise get nothing, the slots the game reuses go the same
    //      way: the budget is what limits the writes, and inside it an allocation that fails ends
    //      the session.
    // The keeper (no allocation failed yet) stops after step 0, or after step 1 when it may write.
    std::size_t freed = 0, given = 0, to_file = 0, last_resort = 0;
    std::uint64_t written_before = swap_written.load(std::memory_order_relaxed), written_here = 0;
    // (EDEN_PACK_APART) The lock is let go: for_write: until the write under way is done (as long as the request may take, and not for a storage
    // that is behind, EDEN_SWAP_SLOW_MS); else until no renderer's request waits for it (50 ms at most, as PackYield). Then it is taken back and the
    // slots are listed anew: another request may have used the list, and a slot may be anything by now. False: the lock is not held, or the game is over.
    const std::size_t listed = recover_order.size();
    const std::uint64_t unread_before = swap_unread;
    bool unread = false;
    std::uint64_t away_ns = 0;
    const auto away = [&](bool for_write) noexcept {
        const std::uint64_t left_ns = SwapNow();
        written_here += swap_written.load(std::memory_order_relaxed) - written_before;
        let_go();
        pack_lock.unlock();
        note.At(for_write ? "waiting for a write of the store, without the packing lock" : "giving way to the renderer, without the packing lock");
        if (for_write) {
            const bool hurry = end_ns == 0;
            if (hurry) swap_hurry.store(true, std::memory_order_release);
            while (swap_job.state.load(std::memory_order_acquire) == SwapJobPosted && (end_ns == 0 || SwapNow() < end_ns) &&
                   (hurry || !SwapStorageSlow()) && service_range.load(std::memory_order_acquire) == range) {
                const timespec pause{0, 100'000};
                nanosleep(&pause, nullptr);
            }
            if (hurry) swap_hurry.store(false, std::memory_order_release);
        }
        for (int i = 0; i < 250 && pack_draw_waiters.load(std::memory_order_acquire) != 0; ++i) { // (they first)
            const timespec pause{0, 200'000};
            nanosleep(&pause, nullptr);
        }
        note.At("waiting to take the packing lock back");
        pack_waiters.fetch_add(1, std::memory_order_acq_rel);
        const std::uint64_t until = SwapNow() + 500'000'000ull; // (as a request waits for it at first)
        bool mine;
        while (!(mine = pack_lock.try_lock()) && SwapNow() < until) {
            const timespec pause{0, 200'000};
            nanosleep(&pause, nullptr);
        }
        pack_waiters.fetch_sub(1, std::memory_order_acq_rel);
        const std::uint64_t took = SwapNow() - left_ns;
        away_ns += took;
        apart_wait_ns.fetch_add(took, std::memory_order_relaxed);
        (for_write ? apart_waits : apart_yields).fetch_add(1, std::memory_order_relaxed);
        if (!mine) return false;
        take();
        written_before = swap_written.load(std::memory_order_relaxed);
        if (service_range.load(std::memory_order_acquire) != range || packed_slots.load(std::memory_order_acquire) == nullptr || cold_since.empty() ||
            recover_order.capacity() < cold_since.size() || cold_since.size() >> RecoverSlotBits != 0)
            return false;
        list_slots();
        return true;
    };
    bool held_still = true;
    // (EglantinePS5) EDEN_RECOVER_SOFT_MS=<ms> (default 10; 0 = as before): the callers ask for 16 MiB more than their allocation needs, so that the next ones find
    // some. A renderer's request that has packed for this long stops once the pool has what the allocation itself needs. The replay thread waits for
    // it, zstd over every slot in turn: in run 413c one request for 26 MiB with 8 free packed 22 MiB out of 55 slots in 227 ms (a frame of 260 ms), and
    // one 18 MiB in 97 ms. The keeper packs the rest on its own thread.
    // EDEN_RECOVER_FRAME_MS (20; 0 = off): a thread whose requests have taken that long together, no more than 33 ms apart, packs only what each
    // allocation needs from then on. No request fails for it: an image that gets no memory is drawn wrong (its writes go to memory it shares).
    static const std::uint64_t soft_all_ns = EnvOr("EDEN_RECOVER_SOFT_MS", 10) * 1'000'000ull, frame_ns = EnvOr("EDEN_RECOVER_FRAME_MS", 20) * 1'000'000ull;
    const std::uint64_t soft_ns = soft_all_ns != 0 && frame_ns != 0 && recover_frame_spent >= frame_ns ? 1 : soft_all_ns;
    constexpr std::size_t AskedOver = std::size_t{16} << 20;
    unsigned soft = 0;
    const auto soft_enough = [&]() noexcept {
        if (soft != 0 || soft_ns == 0 || !apart || !draws || freed == 0 || pool_free + freed + given + AskedOver < asked ||
            SwapNow() - began_ns < soft_ns)
            return;
        soft = static_cast<unsigned>(((bytes - std::min(bytes, freed + given)) >> 20) + 1);
        bytes = std::min(bytes, freed + given);
    };
    for (int step = 0; step < 4 && freed + given < bytes; ++step) {
        if (step == 2) {
            if (keeper) break;
            given = GiveBackIdleBlocks(bytes - freed, !driver, driver && wait);
            continue;
        }
        if (step != 0 && (!idle_mode || keeper == 1 || swap_state.load(std::memory_order_acquire) == 2)) continue;
        // (EDEN_RECOVER_WRITES, default 0, 1: as before; 0: a renderer's or driver's request writes nothing to the swap store itself, only the keeper does,
        // ahead of need. The replay thread waits for those writes: in run 390m nine requests took 0.4 to 0.9 s each for 14 to 49 MiB, and
        // two frames 2 s; in run 390, whose store was full, 28 took 0.7 s in all. With 0: run 391w 0.25 s at most, run 392w none.)
        static const bool writes_too = EnvOr("EDEN_RECOVER_WRITES", 0) != 0;
        if (step != 0 && !writes_too && driver && wait && !keeper) continue;
        static const bool last_resort_on = EnvOr("EDEN_SWAP_LAST_RESORT", 1) != 0;
        if (step == 3 && !last_resort_on) break;
        // (The keeper leaves the quarter of the burst that is kept for failed allocations, and writes
        // only slots unwritten for KeeperColdSeconds.)
        const Swap swap = step == 0 ? Swap::Reuse : keeper ? Swap::Yes : Swap::Urgent;
        PackedSlot* const entries = packed_slots.load(std::memory_order_acquire);
        recovering = true;
        swap_refused = false;
        for (const std::size_t slot : recover_order) {
            // (Enough, or the budget or the store's room has said no: the slots left would be hashed for nothing.)
            soft_enough(); // (EDEN_RECOVER_SOFT_MS)
            if (freed + given >= bytes || (step != 0 && swap_refused)) break;
            if (RecoverTimeUp()) break; // (EglantinePS5, EDEN_RECOVER_MS)
            // (EglantinePS5: the keeper's work waits; a request for memory waits for the lock now, PackYield)
            if (keeper && pack_waiters.load(std::memory_order_acquire) != 0) break;
            if (pack_gives_way && pack_draw_waiters.load(std::memory_order_acquire) != 0) break; // (a renderer's request goes first: below)
            const bool in_file = entries[slot].swap != 0;
            // (EglantinePS5, EDEN_SWAP_GPU_KEEP: the renderer's storage goes in a request's last step, and last in the keeper's
            // round; with 2 never in the keeper's)
            const bool gpu = step != 0 && !in_file && GpuSourceRecent(slot, now);
            if (step != 0 && !in_file) {
                if (keeper && gpu && GpuKeepMode() >= 2) {
                    gpu_passed_over.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                const bool late = Rewritten(slot) != 0 || (gpu && !keeper);
                if (late != (step == 3)) {
                    if (gpu && step == 1 && Rewritten(slot) == 0) gpu_passed_over.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (keeper && now - cold_since[slot] < KeeperColdSeconds) continue;
            }
            const std::uint64_t written = swap_written.load(std::memory_order_relaxed);
            if (PackSlot(*range, slot, swap)) {
                if (gpu && swap_written.load(std::memory_order_relaxed) != written) gpu_taken.fetch_add(1, std::memory_order_relaxed);
                if (pack_released) freed += SparseSlot;
                if (!in_file && entries[slot].swap != 0) {
                    ++to_file;
                    last_resort += step == 3;
                }
                cold_since[slot] = now;
                if (pack_times[slot] < 255) ++pack_times[slot];
            }
        }
        // Slots in units: their idle units go too, with what the store lacks of them written from
        // step 1 on.
        if (freed + given < bytes && step < 2 && !(step != 0 && swap_refused) && UnitsReady() && !RecoverTimeUp() &&
            !(keeper && pack_waiters.load(std::memory_order_acquire) != 0))
            freed += UnitSweep(*range, now, keeper ? IdleSeconds() : UrgentIdleSeconds(), false,
                               step == 0 ? SwapWrites::None : keeper ? SwapWrites::Budget : SwapWrites::Urgent,
                               bytes - freed - given);
        recovering = false;
        if (!apart || draws || freed + given >= bytes || RecoverTimeUp()) continue;
        // (EDEN_PACK_APART) A write goes on (this request's or one left before it), or a renderer's request waits: without the lock, then this step again.
        // (A write still under way after the wait: the storage is behind. The step is over, as when the store refuses.)
        const bool for_write = step != 0 && swap_refused && swap_job.left && aways < 4096;
        if (!for_write && !(pack_gives_way && pack_draw_waiters.load(std::memory_order_acquire) != 0)) continue;
        ++(for_write ? aways : yielded);
        if (!(held_still = away(for_write))) break;
        if (SwapJobSettle() || !for_write) --step;
    }
    if (!held_still && freed + given < bytes) given += GiveBackIdleBlocks(bytes - freed - given, !driver, draws);
    if (pack_lock.owns_lock()) unread = swap_unread != unread_before;
    written_here += pack_lock.owns_lock() ? swap_written.load(std::memory_order_relaxed) - written_before : 0;
    // (EglantinePS5: every slot looked at, in every step, and nothing packed)
    if (!keeper && freed == 0 && given < bytes && !unread && held_still && !RecoverTimeUp())
        if (const std::uint64_t dry = RecoverDryNs(); dry != 0) recover_dry_until.store(SwapNow() + dry, std::memory_order_relaxed);
    if (keeper) {
        keeper_calls.fetch_add(1, std::memory_order_relaxed);
        keeper_bytes.fetch_add(freed, std::memory_order_relaxed);
        return trimmed + freed;
    }
    swap_last_resort.fetch_add(last_resort, std::memory_order_relaxed);
    const bool time_up = end_ns != 0 && SwapNow() >= end_ns;
    if (time_up) recover_timeouts.fetch_add(1, std::memory_order_relaxed);
    if (apart && draws && bytes < asked && freed + given >= bytes) recover_enough = true; // (with what the pool had)
    const auto calls = recover_calls.fetch_add(1, std::memory_order_relaxed);
    recovered_bytes.fetch_add(freed, std::memory_order_relaxed);
    const bool fell_short = freed + given < bytes && recover_short.fetch_add(1, std::memory_order_relaxed) < 100;
    static std::atomic<unsigned> soft_told{0};
    if (driver && (calls < 24 || fell_short || (soft != 0 && soft_told.fetch_add(1, std::memory_order_relaxed) < 200) || (to_file != 0 && calls < 400))) {
        char line[448];
        char more[96] = "";
        if (aways + yielded != 0)
            std::snprintf(more, sizeof(more), " apart: writes %u, gave way %u, %llums without the lock%s", aways, yielded,
                          (unsigned long long)(away_ns / 1'000'000), held_still ? "" : ", not taken back");
        if (soft != 0 && more[0] == 0) std::snprintf(more, sizeof(more), " soft: enough for the allocation, %u MiB left to the keeper", soft - 1);
        const int length = std::snprintf(line, sizeof(line),
            "EDEN_CRAM_PACK recover%s asked=%zuMiB pool_free=%zuMiB packed=%zuMiB idle_blocks=%zuMiB to_swap=%zuMiB "
            "last_resort=%zuMiB swap_written=%lluMiB candidates=%zu took=%llums (for the lock %llu, looking for idle slots %llu)%s%s\n",
            wait ? "" : "_try", asked >> 20, pool_free >> 20, freed >> 20, given >> 20, to_file * (SparseSlot >> 20),
            last_resort * (SparseSlot >> 20),
            (unsigned long long)(written_here >> 20), listed,
            (unsigned long long)((SwapNow() - began_ns) / 1'000'000), (unsigned long long)((locked_ns - began_ns) / 1'000'000),
            (unsigned long long)(probed_ns / 1'000'000), more, time_up ? " time_up" : "");
        if (length > 0) Report(line);
    }
    return trimmed + freed + given;
#else
    (void)bytes;
    (void)wait;
    return 0;
#endif
}
} // namespace

namespace {
// (EglantinePS5, EDEN_RISE_TRIM, default 0: off; headless/main.cpp sets 1 for an adventure game) What the pool has free falling fast: the driver's granules no image is
// on go back now, not once memory is short. In run 371 (an adventure game's area change at 408 s) 270-360 MiB were free inside
// the image blocks all through the play before it, and the keeper asks the driver for them only under its mark
// (EDEN_CRAM_KEEP_FREE_MIB). So while there is less than EDEN_RISE_TRIM_MIB (2048) free and
// it is 64 MiB or more less than at one of the last five looks (a second), and for 3 s after, up to EDEN_RECLAIM_TRIM_STEP_MIB (32)
// goes back at each look, in the keeper's small slices. `ready`: free pieces and the pool reserve. The keeper's thread only.
std::size_t RiseTrimLook(std::size_t ready) noexcept {
#ifdef PS5_NATIVE
    static std::size_t seen[5] = {};
    static unsigned at = 0;
    static std::uint64_t until = 0, trimmed = 0, trimmed_told = 0;
    static unsigned told = 0;
    const std::size_t most = *std::max_element(std::begin(seen), std::end(seen));
    seen[at++ % 5] = ready;
    if (EnvOr("EDEN_RISE_TRIM", 0) == 0 || ready >= EnvOr("EDEN_RISE_TRIM_MIB", 2048) << 20) return 0;
    const std::uint64_t now = SwapNow();
    const bool falling = most >= ready + (std::size_t{64} << 20);
    if (!falling && now >= until) {
        if (trimmed != trimmed_told && told < 32) { // (an episode's end: what it brought)
            char line[160];
            const int length = std::snprintf(line, sizeof(line), "EDEN_RISE_TRIM over: ready=%zuMiB trim=%lluMiB in this episode, %lluMiB in all\n",
                                             ready >> 20, (unsigned long long)((trimmed - trimmed_told) >> 20), (unsigned long long)(trimmed >> 20));
            if (length > 0) Report(line);
            ++told;
        }
        trimmed_told = trimmed;
        return 0;
    }
    if (falling) until = now + 3'000'000'000ull;
    static const std::size_t step = EnvOr("EDEN_RECLAIM_TRIM_STEP_MIB", 32) << 20;
    const std::size_t got = DriverTrimSliced(step);
    trimmed += got;
    return got;
#else
    (void)ready;
    return 0;
#endif
}
// The pool is kept from running empty. Asked back only once an allocation had failed, memory came
// from the thread that draws: 30 requests in a row at a race start of a racing game, each one
// packing slots while a frame waited. So five times a second the keeper's thread looks at what
// the pool has free in 2 MiB pieces, and under EDEN_CRAM_KEEP_FREE_MIB (512; 0: off) it has slots
// nothing has touched for IdleSeconds give their blocks up until 256 MiB more than that is free.
//
// It does that with what costs no write: slots that compress go to the packed store, and slots
// the swap store already has give their blocks up. It used to write slots to the store as well
// (once the pool had stayed under the mark for 3 s). That kept 512 MiB free at all times at the
// storage's cost: in a 30-minute racing game session the keeper had most of 3 GiB written,
// two thirds of it for slots the game wrote over within minutes, while requests after a failed
// allocation, the only ones that show memory is needed, came 42 times. Free memory also draws
// takers: the graphics caches keep more when the pool has more. EDEN_SWAP_KEEPER=1 lets it
// write again (slots unwritten for KeeperColdSeconds and never written again after a while).
// What the pool had free in 2 MiB pieces when the keeper last counted them (it does while the
// largest free block is under its mark), for eden_pool_free_pieces.
std::atomic<std::size_t> pool_free_seen{0};
std::atomic<std::uint64_t> pool_free_seen_ns{0};
// (EglantinePS5) What the keeper counted within the last second is under `bytes` (no count: the largest free block was over its mark).
bool PoolSeenUnder(std::size_t bytes) noexcept {
    const std::uint64_t seen = pool_free_seen_ns.load(std::memory_order_acquire);
    return seen != 0 && seen + 1'000'000'000ull > SwapNow() && pool_free_seen.load(std::memory_order_relaxed) < bytes;
}
