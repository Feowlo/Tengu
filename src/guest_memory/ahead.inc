// SPDX-License-Identifier: GPL-3.0-or-later
// ahead.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Slots brought back before they are touched: the prefetch threads (EDEN_SWAP_PREFETCH), the unpack-ahead threads (EDEN_CRAM_AHEAD); then KeepFree.
// Owns: both groups of threads and the list the reader gave (eden_guest_ahead_begin); the headroom the keeper holds (KeepHeadroom).
// Lock: ahead_mutex for the list, never held around guest memory or a slot's lock; no fault handler takes it.
// Called by: the replay thread before it reads textures (eden_guest_ahead_*); the keeper (KeepFree, SwapInReport).

// ---- (EglantinePS5) The prefetch threads ("Prefetch" above, EDEN_SWAP_PREFETCH) ----
#ifdef PS5_NATIVE
// May a prefetch take a block of the pool now? Not when the keeper counted less than EDEN_SWAP_PREFETCH_FLOOR_MIB (96) free in
// 2 MiB pieces within the last second (no count: the pool's largest block was above the keeper's mark).
bool PrefetchMemoryOk() noexcept {
    static const std::size_t floor = EnvOr("EDEN_SWAP_PREFETCH_FLOOR_MIB", 96) << 20;
    const std::uint64_t seen = pool_free_seen_ns.load(std::memory_order_acquire);
    return seen == 0 || seen + 1'000'000'000ull <= SwapNow() || pool_free_seen.load(std::memory_order_relaxed) >= floor;
}
// One queued slot back from the store (a prefetch thread).
void AheadUnitsOf(SparseRange& range, std::size_t slot, std::uint32_t want, unsigned run) noexcept; // below
// (EDEN_CRAM_NEXT_AHEAD) A packed slot back whole, where the pool has a block for it; a slot another thread is at is left to it.
void PrefetchWholeSlot(SparseRange& range, std::size_t slot) noexcept {
    if (PoolSeenUnder(burst_floor) || !TryLockSlot(range, slot)) return;
    const std::uint8_t state = SlotState(range, slot);
    const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    std::uint8_t to = state;
    const bool back = state == SlotPacked && table != nullptr && table[slot].units && !SlotPinned(slot) && UnpackUnits(range, slot, &to, true);
    UnlockSlot(range, slot, back ? to : state);
    if (back) next_back.fetch_add(1, std::memory_order_relaxed);
}
void PrefetchSlot(SparseRange& range, std::size_t slot) noexcept {
    if ((slot & PrefetchWhole) != 0) { // (EDEN_CRAM_NEXT_AHEAD)
        slot &= ~std::size_t{PrefetchWhole};
        PrefetchWholeSlot(range, slot);
        if (const SlotTables* const tables = slot_tables.load(std::memory_order_acquire); tables != nullptr && slot < tables->slots)
            tables->queued[slot].store(0, std::memory_order_relaxed);
        return;
    }
    if ((slot & PrefetchPinned) != 0) { // (EDEN_CRAM_BURST_AHEAD)
        slot &= ~std::size_t{PrefetchPinned};
        std::uint32_t want = 0; // (packed units only, a hint: AheadUnitsOf looks again under the slot's lock)
        if (PinnedUnits(slot, SlotState(range, slot)))
            for (std::size_t unit = 0; unit < SwapUnits; ++unit)
                if (const std::uint32_t record = swap_units[slot * SwapUnits + unit]; record != UnitZero && (record & UnitHere) == 0) want |= 1u << unit;
        if (want != 0) AheadUnitsOf(range, slot, want, 1);
        if (const SlotTables* const tables = slot_tables.load(std::memory_order_acquire); tables != nullptr && slot < tables->slots)
            tables->queued[slot].store(0, std::memory_order_relaxed);
        return;
    }
    if (const SlotTables* const tables = slot_tables.load(std::memory_order_acquire); tables != nullptr && slot < tables->slots)
        tables->queued[slot].store(0, std::memory_order_relaxed);
    if (!SlotNeedsStore(range, slot)) {
        prefetch_no_store.fetch_add(1, std::memory_order_relaxed); // (touched, or given back, since it was queued)
        return;
    }
    if (!PrefetchMemoryOk()) {
        prefetch_no_memory.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!TryLockSlot(range, slot)) {
        prefetch_busy.fetch_add(1, std::memory_order_relaxed); // (a fault is at it: nothing left to hide)
        return;
    }
    const std::uint8_t state = SlotState(range, slot);
    const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    bool needs = state == SlotPacked && table != nullptr && table[slot].units;
    if (needs && SlotPinned(slot)) needs = false; // (EDEN_CRAM_PIN_UNITS: unit by unit, by its faults)
    if (needs) {
        needs = false;
        for (std::size_t unit = 0; unit < SwapUnits && !needs; ++unit) needs = StoreRecord(swap_units[slot * SwapUnits + unit]);
    }
    const std::uint64_t t0 = SwapNow(), units0 = thread_swap_units;
    std::uint8_t to = state;
    // (EglantinePS5, EDEN_CRAM_BORROW_MIB: what the renderer will read is lent to it here too, while there is room.)
    const bool lends = needs && BorrowTarget() != 0;
    const bool done = needs && (lends ? BorrowSlot(range, slot, true) : UnpackUnits(range, slot, &to, true));
    UnlockSlot(range, slot, done ? to : state);
    if (!needs) prefetch_no_store.fetch_add(1, std::memory_order_relaxed);
    else if (!done) prefetch_no_memory.fetch_add(1, std::memory_order_relaxed);
    else {
        prefetch_done.fetch_add(1, std::memory_order_relaxed);
        prefetch_units.fetch_add(thread_swap_units - units0, std::memory_order_relaxed);
        prefetch_ns.fetch_add(SwapNow() - t0, std::memory_order_relaxed);
    }
}
std::atomic<bool> prefetch_stop{false};
std::thread prefetch_threads[4];
void PrefetchLoop() {
    if (eden_cpu_seconds_label) eden_cpu_seconds_label("cram-prefetch"); // (headless/cpu_seconds.cpp)
    while (!prefetch_stop.load(std::memory_order_acquire)) {
        std::uint32_t slot = 0;
        if (!PrefetchPop(&slot)) {
            // (Fault handlers queue too, and may not wake a thread: looked at every 1 ms for 2 s after a slot was queued, else
            // every 20 ms.)
            const std::uint64_t last = prefetch_last_push_ns.load(std::memory_order_relaxed);
            const timespec pause{0, last != 0 && last + 2'000'000'000ull > SwapNow() ? 1'000'000 : 20'000'000};
            nanosleep(&pause, nullptr);
            continue;
        }
        if (SparseRange* const range = service_range.load(std::memory_order_acquire)) PrefetchSlot(*range, slot);
    }
}
void PrefetchStart() noexcept { // (ServiceStart)
    // (The switches a fault handler reads, read here first: a static's first read takes a lock and the environment's.)
    (void)ReadBatchOn();
    (void)ReadsFirstOn();
    (void)GpuKeepMode();
    if (!PrefetchOn() || !UnitsWanted()) return;
    PrefetchInit();
    prefetch_stop.store(false, std::memory_order_release);
    const std::size_t threads = std::clamp<std::size_t>(EnvOr("EDEN_SWAP_PREFETCH_THREADS", 2), 1, 4);
    for (std::size_t i = 0; i < threads; ++i) prefetch_threads[i] = std::thread(PrefetchLoop);
    prefetch_ready.store(true, std::memory_order_release);
    GangStart(EnvOr("EDEN_CRAM_GANG", 3));
}
void PrefetchStop() noexcept { // (ServiceStop)
    GangStop();
    prefetch_ready.store(false, std::memory_order_release);
    prefetch_stop.store(true, std::memory_order_release);
    for (auto& thread : prefetch_threads)
        if (thread.joinable()) thread.join();
    // (What was still queued is dropped with its marks: a later session starts with an empty queue.)
    if (const SlotTables* const tables = slot_tables.load(std::memory_order_acquire))
        for (std::size_t slot = 0; slot < tables->slots; ++slot) tables->queued[slot].store(0, std::memory_order_relaxed);
}
// ---- (EglantinePS5) Unpack ahead: a list of storage about to be read, unpacked by several threads just ahead of its reader ----
// (EDEN_CRAM_AHEAD, default 1; 0: off. EDEN_CRAM_AHEAD_THREADS, 4, at most 6; EDEN_CRAM_AHEAD_SLOTS, 32.) In run 379
// a sports game made 10,250 textures in one frame of 3,545 ms: the replay thread met 2,280 packed or idle slots
// there, one after another, 2,743 ms in its fault handler (2 MiB of zstd units each time), and 1,990 blocks were lent for at most
// 1,338 packed slots: the same ones again and again, the 64 lent at a time being too few for textures in the order of their IDs.
// The renderer knows the whole list before it starts (vka_tex.c, vka_tex_lazy_make): it goes through it by where the storage lies and
// gives it here (eden_guest_ahead_begin), then says where it is (eden_guest_ahead_at). These threads bring the slots back in that order,
// at most EDEN_CRAM_AHEAD_SLOTS ahead of the reader (half of what may be lent, with EDEN_CRAM_BORROW_MIB), so what is taken for the
// next slot is one the reader has left behind. They do what the reader's fault would have done, so nothing more is held than
// without them: a lent block; without lending the slot becomes Own, and only while the pool has room (PrefetchMemoryOk). What they
// have not begun the reader's fault does itself, and what they are at it waits for. ahead_mutex is never held around guest memory
// or a slot's lock, and no fault handler takes it.
// (EglantinePS5, EDEN_CRAM_AHEAD_UNITS, default 1; 0: left to the reader's faults, as before) A slot in units with a pin (EDEN_CRAM_PIN_UNITS: the GPU
// has a view of it, so it is never lent nor made whole) counted as there already, and the reader met its units one fault at a time: in run 392f's
// 1.2 s frame 129 of the 144 slots listed "were there" while 2,445 faults of the replay thread unpacked their units, 456 ms of the 1,011 ms its new
// textures took. The units the list's storage lies in, and no others, are brought back here: what the reader's faults would have brought back, in the same
// memory, at most the window ahead. AheadUnitRun units at a time under the slot's lock, so the reader never waits for long. While the pool is short
// (AheadMemoryOk) only into free units of the slabs there are.
// (EDEN_CRAM_AHEAD_KEEP, default 1) While every block that may be lent holds a slot the reader comes to within the window, a slot waits its turn (ahead_again) until
// the reader is a place on; before, the block of one of those was taken for it, or it was left to the reader.
struct AheadEntry {
    std::uint32_t slot, pos; // pos: the reader's place in its list at which the slot is first wanted
    std::uint32_t units;     // the units of the slot the list's storage lies in
};
std::mutex ahead_mutex;
std::condition_variable ahead_wake;
std::vector<AheadEntry> ahead_list; // (ahead_mutex, all of these)
std::vector<std::uint32_t> ahead_listed;
std::vector<std::uint32_t> ahead_again; // entries begun that found no block, in their order
std::size_t ahead_again_at = 0;         // the reader's place when the last of them was tried
std::uint64_t ahead_gen = 0;            // which list this is
std::size_t ahead_next = 0, ahead_read = 0, ahead_window = 0;
bool ahead_active = false, ahead_stop = false;
unsigned ahead_waiting = 0;
std::vector<std::thread> ahead_threads;
std::atomic<bool> ahead_ready{false};
enum : unsigned { AheadLists, AheadListed, AheadLent, AheadOwned, AheadWoken, AheadThere, AheadLeft, AheadPassed, AheadNs, AheadCounts, AheadShort = AheadCounts,
                AheadPinned, AheadUnitsBack, AheadUnitsThere, AheadUnitsLeft, AheadUnitsNs, AheadHeld, AheadAll };
// (AheadShort: left to the reader, the pool short. Slots in units with a pin: slots, units brought back, units there already, units left to the reader, ns.
// AheadHeld: tries that found no block to lend and waited for the reader.)
std::atomic<std::uint64_t> ahead_n[AheadAll];
void AheadCount(unsigned what, std::uint64_t n = 1) noexcept { ahead_n[what].fetch_add(n, std::memory_order_relaxed); }
// (EDEN_CRAM_AHEAD_FLOOR_MIB, 512; 0: none) While the pool has less than this free, unpacking ahead takes nothing from it and wakes no Idle slot (packing could
// take that one): it only passes on a block lent before, and leaves the rest to the reader's own faults. The images made from the storage need the pool then.
bool AheadMemoryOk() noexcept {
    const std::size_t floor = EnvOr("EDEN_CRAM_AHEAD_FLOOR_MIB", 512) << 20;
    const std::uint64_t seen = pool_free_seen_ns.load(std::memory_order_acquire);
    return seen == 0 || seen + 1'000'000'000ull <= SwapNow() || pool_free_seen.load(std::memory_order_relaxed) >= floor;
}
constexpr unsigned AheadUnitRun = 4;
void AheadUnitsOf(SparseRange& range, std::size_t slot, std::uint32_t want, unsigned run) noexcept { // `run`: units in one hold of the slot's lock
    const std::uint64_t t0 = SwapNow();
    const std::uintptr_t at = SlotAddress(range, slot);
    std::uint64_t back = 0, there = 0;
    AheadCount(AheadPinned);
    while (want != 0) {
        // (Another thread is at the slot, mostly the reader at one of its units: a moment, not the rest of the slot. One that waits for memory there is left.)
        bool locked = TryLockSlot(range, slot);
        for (unsigned tries = 0; !locked && tries < 40; ++tries) {
            const timespec pause{0, 50'000};
            nanosleep(&pause, nullptr);
            locked = TryLockSlot(range, slot);
        }
        if (!locked) break;
        const std::uint8_t state = SlotState(range, slot);
        if (!PinnedUnits(slot, state)) { // (changed meanwhile: its faults see to it)
            UnlockSlot(range, slot, state);
            break;
        }
        const bool room = AheadMemoryOk();
        std::uint8_t to = state;
        bool ok = true;
        for (unsigned n = 0; ok && want != 0 && n < run;) {
            const unsigned unit = static_cast<unsigned>(__builtin_ctz(want));
            const std::uint32_t bit = 1u << unit;
            const UnitSlot& has = unit_slots[slot];
            if ((has.here & bit) != 0 && (has.idle & bit) == 0) {
                want &= ~bit;
                ++there;
                continue;
            }
            const bool takes = (has.here & bit) == 0 && swap_units[slot * SwapUnits + unit] != UnitZero;
            bool read_only = false;
            ok = (!takes || room || UnitsFree() >= 64) && UnitBack(range, slot, at + unit * SwapUnit, false, &to, &read_only);
            if (!ok) break;
            want &= ~bit;
            ++back;
            ++n;
        }
        UnlockSlot(range, slot, to);
        if (!ok) break;
    }
    AheadCount(AheadUnitsBack, back);
    AheadCount(AheadUnitsThere, there);
    AheadCount(AheadUnitsLeft, static_cast<std::uint64_t>(__builtin_popcount(want)));
    AheadCount(AheadUnitsNs, SwapNow() - t0);
}
// True: no block to lend for it now, and it may be tried again once the reader is further on.
bool AheadSlot(SparseRange& range, std::size_t slot, std::uint32_t units) noexcept {
    const std::uint8_t seen = SlotState(range, slot);
    if (PinnedUnits(slot, seen) && EnvOr("EDEN_CRAM_AHEAD_UNITS", 1) != 0) {
        AheadUnitsOf(range, slot, units, AheadUnitRun);
        return false;
    }
    if ((seen != SlotPacked && seen != SlotIdle) || (seen == SlotPacked && IsBorrowed(slot))) {
        AheadCount(AheadThere);
        return false;
    }
    const bool room = AheadMemoryOk();
    if (!room && (seen == SlotIdle || BorrowTarget() == 0)) {
        AheadCount(AheadShort);
        return false;
    }
    if (!TryLockSlot(range, slot)) { // (another thread is at it)
        AheadCount(AheadLeft);
        return false;
    }
    const std::uint64_t t0 = SwapNow();
    const std::uint8_t state = SlotState(range, slot);
    const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    std::uint8_t to = state;
    unsigned what = AheadLeft;
    bool hold = false;
    if (PinnedUnits(slot, state)) {
        what = AheadThere; // (EDEN_CRAM_PIN_UNITS: unit by unit, by its faults)
    } else if (state == SlotIdle) {
        if (room) to = WakeIdle(range, slot);
        what = room ? AheadWoken : AheadShort;
    } else if (state == SlotPacked && table != nullptr && table[slot].units) {
        if (BorrowTarget() != 0) {
            // (None of it mapped, or it cannot be lent at all: BorrowSlot.)
            const bool lendable = !SlotPinned(slot) && (unit_slots[slot].here & ~unit_slots[slot].idle) == 0;
            if (BorrowSlot(range, slot, false, true, !room)) what = AheadLent;
            else if (lendable && AheadKeep()) hold = true;
            else if (!room) what = AheadShort;
        } else if (PrefetchMemoryOk() && UnpackUnits(range, slot, &to, true)) {
            what = AheadOwned;
        } else {
            to = state;
        }
    } else if (state != SlotPacked) {
        what = AheadThere;
    }
    UnlockSlot(range, slot, to);
    AheadCount(hold ? AheadHeld : what);
    AheadCount(AheadNs, SwapNow() - t0);
    return hold;
}
void AheadSoon() noexcept { // (ahead_mutex) the place the window ends at (AheadWants)
    if (ahead_list.empty()) return;
    ahead_soon.store(ahead_list[std::min(ahead_read + ahead_window, ahead_list.size()) - 1].pos, std::memory_order_relaxed);
}
void AheadLoop() {
    if (eden_cpu_seconds_label) eden_cpu_seconds_label("cram-ahead"); // (headless/cpu_seconds.cpp)
    std::unique_lock lock{ahead_mutex};
    for (;;) {
        if (ahead_stop) return;
        if (ahead_active && ahead_next < ahead_read) { // (the reader went past what nobody had begun)
            AheadCount(AheadPassed, ahead_read - ahead_next);
            ahead_next = ahead_read;
        }
        while (ahead_active && !ahead_again.empty() && ahead_again.front() < ahead_read) { // (the same)
            AheadCount(AheadPassed);
            ahead_again.erase(ahead_again.begin());
        }
        std::size_t at;
        if (ahead_active && !ahead_again.empty() && ahead_again_at != ahead_read) { // (the reader is further on: a block may be free)
            at = ahead_again.front();
            ahead_again.erase(ahead_again.begin());
        } else if (ahead_active && ahead_next < ahead_list.size() && ahead_next < ahead_read + ahead_window) {
            at = ahead_next++;
        } else {
            ++ahead_waiting;
            ahead_wake.wait(lock);
            --ahead_waiting;
            continue;
        }
        const AheadEntry entry = ahead_list[at];
        const std::uint64_t gen = ahead_gen;
        const std::size_t read = ahead_read;
        lock.unlock();
        SparseRange* const range = service_range.load(std::memory_order_acquire);
        const bool hold = range != nullptr && AheadSlot(*range, entry.slot, entry.units);
        lock.lock();
        if (hold && ahead_active && gen == ahead_gen) {
            ahead_again.insert(std::lower_bound(ahead_again.begin(), ahead_again.end(), static_cast<std::uint32_t>(at)), static_cast<std::uint32_t>(at));
            ahead_again_at = read;
        }
    }
}
void AheadStart() noexcept { // (ServiceStart)
    if (EnvOr("EDEN_CRAM_AHEAD", 1) == 0 || !UnitsWanted()) return;
    ahead_stop = ahead_active = false;
    const std::size_t threads = std::clamp<std::size_t>(EnvOr("EDEN_CRAM_AHEAD_THREADS", 4), 1, 6);
    for (std::size_t i = 0; i < threads; ++i) ahead_threads.emplace_back(AheadLoop);
    ahead_ready.store(true, std::memory_order_release);
}
void AheadStop() noexcept { // (ServiceStop)
    {
        const std::lock_guard lock{ahead_mutex};
        ahead_ready.store(false, std::memory_order_release);
        ahead_active = false;
        ahead_reading.store(false, std::memory_order_release);
        ahead_stop = true;
        ahead_list.clear();
        ahead_again.clear();
    }
    ahead_wake.notify_all();
    for (auto& thread : ahead_threads) thread.join();
    ahead_threads.clear();
}
#endif
// The EDEN_CRAM_AHEAD line: so far, every 10 s or so and only when a list was given since (the keeper's thread).
[[maybe_unused]] void AheadReport() noexcept {
    GangReport();
#ifdef PS5_NATIVE
    static std::uint64_t last_ns = 0, told = 0;
    const std::uint64_t now = SwapNow(), lists = ahead_n[AheadLists].load(std::memory_order_relaxed) + burst_slots.load(std::memory_order_relaxed) + next_slots.load(std::memory_order_relaxed);
    if (lists == told || now - last_ns < 10'000'000'000ull) return;
    last_ns = now;
    told = lists;
    const auto n = [](unsigned what) noexcept { return (unsigned long long)ahead_n[what].load(std::memory_order_relaxed); };
    char line[640];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM_AHEAD so far: next_slots=%llu/%llu burst_slots=%llu lists=%llu slots=%llu lent=%llu owned=%llu woken=%llu there=%llu left_to_reader=%llu passed_by_reader=%llu "
        "thread_ms=%llu borrowed_in_all=%llu pool_short=%llu held_for_a_block=%llu | pinned slots=%llu units_back=%llu units_there=%llu units_left=%llu "
        "units_ms=%llu\n", (unsigned long long)next_slots.load(std::memory_order_relaxed), (unsigned long long)next_back.load(std::memory_order_relaxed), (unsigned long long)burst_slots.load(std::memory_order_relaxed), n(AheadLists), n(AheadListed), n(AheadLent), n(AheadOwned), n(AheadWoken), n(AheadThere),
        n(AheadLeft), n(AheadPassed), n(AheadNs) / 1'000'000, (unsigned long long)borrow_made.load(std::memory_order_relaxed), n(AheadShort), n(AheadHeld), n(AheadPinned),
        n(AheadUnitsBack), n(AheadUnitsThere), n(AheadUnitsLeft), n(AheadUnitsNs) / 1'000'000);
    if (length > 0) Report(line);
#endif
}
// (EglantinePS5) The EDEN_SWAP_IN line: what the last 10 s (or so: the keeper's thread prints it between its rounds) cost in
// swap-ins and who waited for them; nothing when nothing happened. ms are summed over threads.
[[maybe_unused]] void SwapInReport() noexcept {
    static std::uint64_t last_ns = 0; // (the keeper's thread only)
    const std::uint64_t now = SwapNow();
    if (last_ns != 0 && now - last_ns < 10'000'000'000ull) return;
    const double window_s = last_ns != 0 ? double(now - last_ns) / 1e9 : 0.0;
    last_ns = now;
    // Cumulative counters, and what they were at the last line.
    enum { F = 0, FN = 3, U = 6, W = 9, WN = 12, BW = 15, BR = 18, Preads = 21, Pbytes, Pns, Appends, Abytes, Ans, Deferred, Pauses, PauseNs,
           Pq, Pdone, Punits, Pns2, Pstore, Pmem, Pbusy, Pfull, Gcalls, Gpassed, Gtaken, N };
    static std::uint64_t before[N];
    std::uint64_t at[N];
    for (unsigned c = 0; c < WaitClasses; ++c) {
        at[F + c] = swap_in.faults[c].load(std::memory_order_relaxed);
        at[FN + c] = swap_in.fault_ns[c].load(std::memory_order_relaxed);
        at[U + c] = swap_in.units[c].load(std::memory_order_relaxed);
        at[W + c] = swap_in.waits[c].load(std::memory_order_relaxed);
        at[WN + c] = swap_in.wait_ns[c].load(std::memory_order_relaxed);
        at[BW + c] = swap_in.behind_write[c].load(std::memory_order_relaxed);
        at[BR + c] = swap_in.behind_read[c].load(std::memory_order_relaxed);
    }
    at[Preads] = swap_in_preads.load(std::memory_order_relaxed);
    at[Pbytes] = swap_in_bytes.load(std::memory_order_relaxed);
    at[Pns] = swap_in_read_ns.load(std::memory_order_relaxed);
    at[Appends] = swap_appends.load(std::memory_order_relaxed);
    at[Abytes] = swap_written.load(std::memory_order_relaxed) + asset_written.load(std::memory_order_relaxed);
    at[Ans] = swap_write_ns.load(std::memory_order_relaxed);
    at[Deferred] = swap_deferred_for_reads.load(std::memory_order_relaxed);
    at[Pauses] = swap_write_pauses.load(std::memory_order_relaxed);
    at[PauseNs] = swap_write_pause_ns.load(std::memory_order_relaxed);
    at[Pq] = prefetch_queued_n.load(std::memory_order_relaxed);
    at[Pdone] = prefetch_done.load(std::memory_order_relaxed);
    at[Punits] = prefetch_units.load(std::memory_order_relaxed);
    at[Pns2] = prefetch_ns.load(std::memory_order_relaxed);
    at[Pstore] = prefetch_no_store.load(std::memory_order_relaxed);
    at[Pmem] = prefetch_no_memory.load(std::memory_order_relaxed);
    at[Pbusy] = prefetch_busy.load(std::memory_order_relaxed);
    at[Pfull] = prefetch_full.load(std::memory_order_relaxed);
    at[Gcalls] = gpu_source_calls.load(std::memory_order_relaxed);
    at[Gpassed] = gpu_passed_over.load(std::memory_order_relaxed);
    at[Gtaken] = gpu_taken.load(std::memory_order_relaxed);
    std::uint64_t d[N];
    bool any = false;
    for (int i = 0; i < N; ++i) {
        d[i] = at[i] - before[i];
        before[i] = at[i];
        any = any || (d[i] != 0 && i != Gcalls); // (stamps alone are no news)
    }
    const std::uint64_t read_max = swap_in_read_max_ns.exchange(0, std::memory_order_relaxed);
    const std::uint64_t write_max = swap_write_max_ns.exchange(0, std::memory_order_relaxed);
    if (!any || window_s == 0.0) return;
    const auto ms = [](std::uint64_t ns) noexcept { return double(ns) / 1e6; };
    char line[2048];
    int n = std::snprintf(line, sizeof(line), "EDEN_SWAP_IN %.1fs: swap-ins by the thread that waited: renderer %llu (%llu units, %.1f ms), "
                          "guest cores %llu (%llu units, %.1f ms), other %llu (%llu units, %.1f ms); waits for a slot another thread held: ",
                          window_s, (unsigned long long)d[F + WaitRenderer], (unsigned long long)d[U + WaitRenderer], ms(d[FN + WaitRenderer]),
                          (unsigned long long)d[F + WaitGuest], (unsigned long long)d[U + WaitGuest], ms(d[FN + WaitGuest]),
                          (unsigned long long)d[F + WaitOther], (unsigned long long)d[U + WaitOther], ms(d[FN + WaitOther]));
    static const char* const names[WaitClasses] = {"renderer", "guest cores", "other"};
    for (unsigned c = 0; c < WaitClasses && n > 0 && n < static_cast<int>(sizeof(line)); ++c)
        n += std::snprintf(line + n, sizeof(line) - n, "%s%s %llu (%.1f ms; behind a send to the store %llu, behind a read back %llu)",
                           c ? ", " : "", names[c], (unsigned long long)d[W + c], ms(d[WN + c]), (unsigned long long)d[BW + c],
                           (unsigned long long)d[BR + c]);
    if (n > 0 && n < static_cast<int>(sizeof(line)))
        n += std::snprintf(line + n, sizeof(line) - n,
                           "; store reads %llu (%.1f MiB, %.2f ms each, longest %.1f ms); store writes %llu (%.1f MiB, %.1f ms each, longest %.1f ms), "
                           "keeper writes left for reads %llu, write pieces paused for reads %llu (%.1f ms); prefetch: queued %llu, brought back %llu "
                           "slots (%llu units, %.1f ms), passed over: nothing in the store %llu, pool short %llu, slot busy %llu, queue full %llu; "
                           "renderer storage (EDEN_SWAP_GPU_KEEP=%u): stamps %llu, passed over for other slots %llu, written anyway %llu\n",
                           (unsigned long long)d[Preads], double(d[Pbytes]) / 1048576.0, d[Preads] ? ms(d[Pns]) / double(d[Preads]) : 0.0, ms(read_max),
                           (unsigned long long)d[Appends], double(d[Abytes]) / 1048576.0, d[Appends] ? ms(d[Ans]) / double(d[Appends]) : 0.0,
                           ms(write_max), (unsigned long long)d[Deferred], (unsigned long long)d[Pauses], ms(d[PauseNs]), (unsigned long long)d[Pq],
                           (unsigned long long)d[Pdone], (unsigned long long)d[Punits], ms(d[Pns2]), (unsigned long long)d[Pstore],
                           (unsigned long long)d[Pmem], (unsigned long long)d[Pbusy], (unsigned long long)d[Pfull], GpuKeepMode(),
                           (unsigned long long)d[Gcalls], (unsigned long long)d[Gpassed], (unsigned long long)d[Gtaken]);
    if (n > 0 && n < static_cast<int>(sizeof(line))) Report(line);
    // (EglantinePS5, EDEN_PACK_APART) So far; only when it has done something since. The longest wait: since the last line.
    static std::uint64_t apart_told = 0;
    const std::uint64_t apart_all = apart_waits.load(std::memory_order_relaxed) + apart_yields.load(std::memory_order_relaxed) +
                                    apart_pool_had.load(std::memory_order_relaxed) + apart_pool_later.load(std::memory_order_relaxed);
    if (apart_all != apart_told) {
        apart_told = apart_all;
        n = std::snprintf(line, sizeof(line), "EDEN_PACK_APART so far: writes of the store waited for without the packing lock %llu, the lock let go for a "
                          "renderer's request %llu (%llu ms in all); renderer's requests the pool had enough for: at once %llu, while they waited %llu; "
                          "their longest wait for the lock since the last line %.1f ms\n",
                          (unsigned long long)apart_waits.load(std::memory_order_relaxed), (unsigned long long)apart_yields.load(std::memory_order_relaxed),
                          (unsigned long long)(apart_wait_ns.load(std::memory_order_relaxed) / 1'000'000),
                          (unsigned long long)apart_pool_had.load(std::memory_order_relaxed), (unsigned long long)apart_pool_later.load(std::memory_order_relaxed),
                          double(apart_draw_wait_max_ns.exchange(0, std::memory_order_relaxed)) / 1e6);
        if (n > 0 && n < static_cast<int>(sizeof(line))) Report(line);
    }
    // (EglantinePS5, EDEN_SWAP_WRITER, EDEN_RECOVER_MS, EDEN_RECOVER_WINDOW_MS) So far; only when one of them has moved.
    static std::uint64_t told = 0;
    const std::uint64_t left = swap_jobs_left.load(std::memory_order_relaxed), up = recover_timeouts.load(std::memory_order_relaxed),
                        refused = recover_window_refused.load(std::memory_order_relaxed);
    if (left + up + refused == told) return;
    told = left + up + refused;
    n = std::snprintf(line, sizeof(line), "EDEN_SWAP_WRITER so far: writes nobody waited out %llu (settled %llu), requests whose time was up %llu, "
                      "requests answered without packing (3 s of 10 used up) %llu; pieces over EDEN_SWAP_SLOW_MS %llu, rests after them %.1f s\n", (unsigned long long)left,
                      (unsigned long long)swap_jobs_settled.load(std::memory_order_relaxed), (unsigned long long)up, (unsigned long long)refused,
                      (unsigned long long)swap_slow_pieces.load(std::memory_order_relaxed), double(swap_rest_ns.load(std::memory_order_relaxed)) / 1e9);
    if (n > 0 && n < static_cast<int>(sizeof(line))) Report(line);
}
std::size_t KeepFreeMark() noexcept {
    // (EglantinePS5) Read each time: per-title defaults are set once the game is known, after the
    // keeper has started.
    return EnvOr("EDEN_CRAM_KEEP_FREE_MIB", 512) << 20;
}
// (EglantinePS5, EDEN_SWAP_COUNT_HELD, default 1; 0: as before; read each time) Before the keeper writes to the swap store: memory the renderer's
// image blocks have left within the last RADV_PS5_TRIM_QUARANTINE_MS (10 s) goes back to the pool by itself, for no write. The keeper did not see it: in
// run 446 and run 447 (an adventure game, 410-530 s) up to 412 MiB stood there while it filled the store's 512 MiB. So it packs in memory
// as before and writes only when the pool lacks that much even with those pieces, or has under half its mark now: they come up to 10 s
// later. EDEN_SWAP_HELD line with the scanner's report.
#ifdef PS5_NATIVE
} // namespace
extern "C" [[gnu::weak]] unsigned long long vka_imem_held(void); // (video_core/nvn_direct/.../vka_imgmem.c; absent without that renderer)
namespace {
#endif
bool HeldSuffices(std::size_t free, std::size_t goal, std::size_t mark) noexcept {
#ifdef PS5_NATIVE
    if (free >= goal || free < mark / 2 || &vka_imem_held == nullptr || EnvOr("EDEN_SWAP_COUNT_HELD", 1) == 0) return false;
    const std::uint64_t held = vka_imem_held();
    held_asked.fetch_add(1, std::memory_order_relaxed);
    if (held > held_most.load(std::memory_order_relaxed)) held_most.store(held, std::memory_order_relaxed); // (the keeper's thread only)
    if (free + held < goal) return false;
    held_put_off.fetch_add(1, std::memory_order_relaxed);
    return true;
#else
    (void)free, (void)goal, (void)mark;
    return false;
#endif
}
// (EglantinePS5, EDEN_CRAM_HEADROOM_MIB, default 0: off; headless/main.cpp sets 1792 for an adventure game) Room made in the
// calm minutes for the next area change, above the keeper's mark. In run 371 the game's play stood at ~1,300 MiB free (the
// pool reserve with it), over its mark of 1,024, so nothing was packed for minutes; then one area change took more than
// that within 5 s, and the keeper began to write 3 s into it, too late. Between the mark and this figure the keeper now
// takes guest memory nothing touches a little at a time: EDEN_CRAM_HEADROOM_STEP_MIB (32) every EDEN_CRAM_HEADROOM_S (4)
// seconds, every 10 s after a round that found under a quarter of it. By the keeper's own rules otherwise: the driver's granules no image is on, slots that pack first, and to the
// swap store (with EDEN_SWAP_KEEPER=1) only those unwritten for a minute, within its budget and its size
// `counted`: ready is the pool's free pieces and the reserve; else the free part is only its largest block (counted here)
void KeepHeadroom(std::size_t ready, std::size_t reserve_held, bool counted) noexcept {
    std::size_t goal = EnvOr("EDEN_CRAM_HEADROOM_MIB", 0) << 20;
    goal -= std::min(goal, pin_kept.load(std::memory_order_relaxed)); // (EDEN_CRAM_PIN_PLENTY_MIB: that much is there to be packed)
    if (goal == 0 || ready >= goal) return;
    static std::uint64_t next = 0, taken = 0; // the keeper's thread only
    static unsigned told = 0;
    const std::uint64_t now = SwapNow();
    if (now < next) return;
    const std::uint64_t pause = std::max<std::uint64_t>(EnvOr("EDEN_CRAM_HEADROOM_S", 4), 1) * 1'000'000'000ull;
    if (!counted) ready = PoolFreePieces() + reserve_held;
    if (ready >= goal) {
        next = now + pause;
        return;
    }
    const std::size_t step = std::min(goal - ready, EnvOr("EDEN_CRAM_HEADROOM_STEP_MIB", 32) << 20);
    const bool write = EnvOr("EDEN_SWAP_KEEPER", 0) != 0 && !HeldSuffices(ready, goal, KeepFreeMark());
    const std::size_t got = RecoverMemory(step, false, true, write ? 2 : 1);
    taken += got;
    const std::uint64_t after = SwapNow();
    next = after + (got < step / 4 ? std::max<std::uint64_t>(pause, 10'000'000'000ull) : pause);
    if (told < 64) {
        ++told;
        char line[200];
        const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM_HEADROOM ready=%zuMiB goal=%zuMiB got=%zuMiB in %llu ms, %lluMiB so far\n",
                                         ready >> 20, goal >> 20, got >> 20, (unsigned long long)((after - now) / 1'000'000ull),
                                         (unsigned long long)(taken >> 20));
        if (length > 0) Report(line);
    }
}
void KeepFree() noexcept {
#ifdef PS5_NATIVE
    const std::size_t mark = KeepFreeMark();
    if (service_range.load(std::memory_order_acquire) == nullptr) return;
    // (EglantinePS5, EDEN_RECOVER_PROBE) A renderer's request found few Idle slots: more of them now, here.
    if (probe_wanted.load(std::memory_order_relaxed)) (void)RecoverMemory(SparseSlot, false, false, 1);
    // One call first: a pool whose largest free block is that large has that much free.
    const auto total = sceKernelGetDirectMemorySize();
    std::int64_t start = 0;
    std::size_t largest = 0;
    if (total <= 0 || &sceKernelAvailableDirectMemorySize == nullptr ||
        sceKernelAvailableDirectMemorySize(0, total, SparseSlot, &start, &largest) != 0)
        return;
    // (EglantinePS5) The pool reserve first (its own switch, EDEN_POOL_RESERVE_MIB): what the pool has free in 2 MiB
    // pieces is counted (a walk of the pool) when its largest block does not say enough.
    const bool reserve_on = PoolReserveTarget() != 0;
    const bool count = largest < mark || (reserve_on && largest < PoolFloor() + (std::size_t{32} << 20));
    std::size_t free_pieces = count ? PoolFreePieces() : largest;
    if (count) {
        pool_free_seen.store(free_pieces, std::memory_order_relaxed);
        pool_free_seen_ns.store(SwapNow(), std::memory_order_release);
    }
    std::size_t reserve_held = 0;
    KeepPoolReserve(&free_pieces, &reserve_held);
    if (reserve_held >= pool_reserve_hard.load(std::memory_order_relaxed)) // (EDEN_POOL_FRAME_MIB: once the reserve has its hard part)
        free_pieces -= std::min(free_pieces, FrameKeepFill(free_pieces, PoolFloor() + (std::size_t{16} << 20)));
    ReclaimEarlyLook(free_pieces, reserve_held); // (EglantinePS5) what is ready held between its marks, early
    free_pieces += RiseTrimLook(free_pieces + reserve_held);
    if (mark == 0 || !PackEnabled() || packed_slots.load(std::memory_order_acquire) == nullptr) return;
    if (largest >= mark) {
        KeepHeadroom(free_pieces + reserve_held, reserve_held, count);
        return;
    }
    static std::uint64_t below_since = 0; // the keeper's thread only
    // (EglantinePS5) What the reserve holds counts as free: it goes to the first request that needs it.
    free_pieces += reserve_held;
    if (free_pieces >= mark) {
        below_since = 0;
        KeepHeadroom(free_pieces, reserve_held, true);
        return;
    }
    // Packing in memory at once. To the swap store, when it may at all (EDEN_SWAP_KEEPER=1), only
    // when the pool has stayed under the mark for 3 s or has a quarter of it left: a race start
    // takes 2 GB and gives half of it back within seconds.
    const bool may_write = EnvOr("EDEN_SWAP_KEEPER", 0) != 0; // (EglantinePS5) each time: per-title default
    const std::uint64_t now = SwapNow();
    if (below_since == 0) below_since = now;
    const bool write = may_write && (now - below_since >= 3'000'000'000ull || free_pieces < mark / 4) &&
                       !HeldSuffices(free_pieces, mark, mark); // (EDEN_SWAP_COUNT_HELD)
    // (EglantinePS5) At most EDEN_SWAP_KEEPER_CHUNK_MIB (64) a call: the call holds pack_mutex, and
    // a failed allocation's request waits for it. Asked for the whole 768 MiB at once, the keeper
    // wrote 596 MiB in one call and an adventure game's GPU thread waited 6 s for it.
    static const std::size_t chunk = EnvOr("EDEN_SWAP_KEEPER_CHUNK_MIB", 64) << 20;
    std::size_t want = mark + (std::size_t{256} << 20) - free_pieces;
    if (chunk != 0) want = std::min(want, chunk);
    (void)RecoverMemory(want, false, true, write ? 2 : 1);
#endif
}
} // namespace
// (EglantinePS5, EDEN_CRAM_AHEAD: "Unpack ahead" above) A reader is about to go through `n` pieces of storage (the backing's
// addresses, as eden_guest_prefetch) in this order; pos[i], not falling, is its own place at piece i. Returns how many slots were
// listed; 0: none, or another reader's list is under way (then the two calls below are not for this one).
extern "C" std::size_t eden_guest_ahead_begin(const void* const* hosts, const std::size_t* bytes, const unsigned* pos, std::size_t n) noexcept {
#ifdef PS5_NATIVE
    if (!ahead_ready.load(std::memory_order_acquire)) return 0;
    const std::lock_guard lock{ahead_mutex};
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    if (range == nullptr || ahead_active || ahead_stop) return 0;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed), end = range->end;
    const std::size_t lends = BorrowTarget();
    ahead_window = std::clamp<std::size_t>(EnvOr("EDEN_CRAM_AHEAD_SLOTS", 32), 1, 256);
    if (lends != 0) ahead_window = std::max<std::size_t>(std::min(ahead_window, lends / 2), 1);
    ahead_list.clear();
    ahead_again.clear();
    ahead_reading.store(false, std::memory_order_release);
    const std::size_t slots = (end - begin) / SparseSlot;
    ahead_listed.assign(slots, 0); // (where each slot was listed last, + 1)
    std::atomic<std::uint64_t>* last_at = ahead_last.load(std::memory_order_relaxed); // (AheadWants)
    if (last_at == nullptr || ahead_last_slots.load(std::memory_order_relaxed) < slots) {
        // (Made once: a fault handler may be reading the one before, which stays.)
        last_at = new (std::nothrow) std::atomic<std::uint64_t>[slots]();
        if (last_at == nullptr) return 0;
        ahead_last_slots.store(0, std::memory_order_release);
        ahead_last.store(last_at, std::memory_order_release);
        ahead_last_slots.store(slots, std::memory_order_release);
    } else {
        for (std::size_t slot = 0; slot < slots; ++slot) last_at[slot].store(0, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < n; ++i) {
        const auto at = reinterpret_cast<std::uintptr_t>(hosts[i]);
        if (at < begin || at >= end || bytes[i] == 0) continue;
        const std::size_t last = (std::min<std::uintptr_t>(at + bytes[i], end) - 1 - begin) / SparseSlot;
        for (std::size_t slot = (at - begin) / SparseSlot; slot <= last; ++slot) {
            // (Listed a moment ago: still there. A lent block may be another slot's by the time it is wanted again.)
            const std::uintptr_t slot_at = begin + slot * SparseSlot, from = std::max(at, slot_at);
            const std::uint32_t units = PinUnitMask(from - slot_at, std::min<std::uintptr_t>(std::min<std::uintptr_t>(at + bytes[i], end), slot_at + SparseSlot) - from);
            const std::uint64_t places = last_at[slot].load(std::memory_order_relaxed);
            last_at[slot].store((places != 0 ? places >> 32 : pos[i]) << 32 | (pos[i] + 1), std::memory_order_relaxed);
            if (const std::uint32_t was = ahead_listed[slot]; was != 0 && (lends == 0 || ahead_list.size() + 1 - was < ahead_window)) {
                ahead_list[was - 1].units |= units;
                continue;
            }
            ahead_list.push_back({static_cast<std::uint32_t>(slot), pos[i], units});
            ahead_listed[slot] = static_cast<std::uint32_t>(ahead_list.size());
        }
    }
    if (ahead_list.empty()) return 0;
    ahead_next = ahead_read = 0;
    ++ahead_gen;
    ahead_read_now.store(0, std::memory_order_relaxed);
    AheadSoon();
    ahead_reading.store(AheadKeep(), std::memory_order_release);
    ahead_active = true;
    AheadCount(AheadLists);
    AheadCount(AheadListed, ahead_list.size());
    ahead_wake.notify_all();
    return ahead_list.size();
#else
    (void)hosts, (void)bytes, (void)pos, (void)n;
    return 0;
#endif
}
// The reader begins with its place `pos`.
extern "C" void eden_guest_ahead_at(unsigned pos) noexcept {
#ifdef PS5_NATIVE
    const std::lock_guard lock{ahead_mutex};
    const std::size_t was = ahead_read;
    while (ahead_read < ahead_list.size() && ahead_list[ahead_read].pos < pos) ++ahead_read;
    ahead_read_now.store(pos, std::memory_order_relaxed);
    if (ahead_read != was) AheadSoon();
    if (ahead_read != was && ahead_waiting != 0) ahead_wake.notify_all();
#else
    (void)pos;
#endif
}
// The reader is through: what was not begun is dropped.
extern "C" void eden_guest_ahead_end(void) noexcept {
#ifdef PS5_NATIVE
    const std::lock_guard lock{ahead_mutex};
    ahead_active = false;
    ahead_reading.store(false, std::memory_order_release);
    ahead_list.clear();
    ahead_again.clear();
#endif
}
// So far: lists, slots listed, lent, made Own, woken, found there, left to the reader, passed by it, the threads' ns; blocks lent in all.
extern "C" void eden_guest_ahead_counts(unsigned long long out[10]) noexcept {
#ifdef PS5_NATIVE
    for (unsigned i = 0; i < AheadCounts; ++i) out[i] = ahead_n[i].load(std::memory_order_relaxed);
    out[AheadCounts] = borrow_made.load(std::memory_order_relaxed);
#else
    for (unsigned i = 0; i < 10; ++i) out[i] = 0;
#endif
}
// So far: slots left to the reader with the pool short, slots in units with a pin, their units brought back, there already, left to the reader, the
// threads' ns on them, tries that found no block to lend and waited for the reader.
extern "C" void eden_guest_ahead_more(unsigned long long out[7]) noexcept {
    for (unsigned i = 0; i < 7; ++i)
#ifdef PS5_NATIVE
        out[i] = ahead_n[AheadShort + i].load(std::memory_order_relaxed);
#else
        out[i] = 0;
#endif
}

// So far: the renderer's threads' own unpacks and wakes while a list was under way (AheadNoteFault).
extern "C" void eden_guest_ahead_faults(unsigned long long out[6]) noexcept {
    for (unsigned i = 0; i < 6; ++i)
#ifdef PS5_NATIVE
        out[i] = ahead_missed[i].load(std::memory_order_relaxed);
#else
        out[i] = 0;
#endif
}

