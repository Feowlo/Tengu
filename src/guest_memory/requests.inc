// SPDX-License-Identifier: GPL-3.0-or-later
// requests.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The outside's way in to ask for memory or how much there is: eden_memory_recover (the driver), _try (the heap), eden_pool_pressure and the numbers.
// Owns: the counts of those calls for the hitch report. Lock: none itself; RecoverMemory takes pack_mutex.
// Called by: direct_memory.c, the heap (heap_pages.cpp), the renderer's budget (tex_budget.inc, vka_imgmem.c), the crash report.

// Waits for the scanner if it is packing (the driver's allocations).
// (EglantinePS5, 5863e62) The heap's empty pieces go back too when that was not enough
// (headless/heap_arenas.inc; not for the heap's own requests, which hold its growth lock and use
// eden_memory_recover_try).
extern "C" [[gnu::weak]] std::size_t eden_heap_trim(void);
// (EglantinePS5, measurement) Which blocks keep the heap's scratch arenas, after a long recovery (EDEN_HEAP_SCRATCH_PIN=1:
// headless/heap_arenas.inc; nothing without it, and not more than every 5 s).
extern "C" [[gnu::weak]] void eden_heap_scratch_pin_report(const char* why);
// (EglantinePS5, measurement) Its calls and time, for the replay's hitch report (vka_perf.c, DM_VK_HITCH_MS): the
// graphics driver's allocations wait here while the service packs memory.
namespace {
std::atomic<std::uint64_t> recover_wait_calls{0}, recover_wait_ns{0}, recover_wait_max{0};
// (EglantinePS5) A request of the driver's for up to EDEN_RECOVER_FAST_MIB (default 64; 0: off) takes
// the driver's trim and then the blocks the service keeps idle (kept for unpacking, then the guest's
// reserve: GiveBackIdleBlocks, until now the third step) before it waits for pack_mutex and packs.
// The requests come from the thread that records the frame (an image bound into a block whose
// granules were given back, a new block, a scratch block): in a cold 4P racing game race each
// one waited 150-250 ms for the scanner's pass, packed 16-32 MiB and wrote up to 22 MiB to the swap
// store (~11 ms a MiB there), while 128 MiB of reserve and ~200 MiB kept for unpacking sat idle
// (bench-t-4p, 163-167 s). The blocks given back are made up in the background: the keeper packs
// slots nothing touches while the pool is short (KeepFree) and the reserve fills again from what
// that frees (FillReserve, after the 2 s hold GiveBackIdleBlocks sets).
#ifdef PS5_NATIVE
std::size_t RecoverFast(std::size_t bytes) noexcept {
    static const std::size_t most = EnvOr("EDEN_RECOVER_FAST_MIB", 64) << 20;
    if (most == 0 || bytes > most || service_range.load(std::memory_order_acquire) == nullptr) return 0;
    std::size_t got = 0;
    if (&eden_radv_private_radv_ps5_eden_trim != nullptr) got = static_cast<std::size_t>(eden_radv_private_radv_ps5_eden_trim(bytes));
    if (got < bytes) {
        const std::size_t given = GiveBackIdleBlocks(bytes - got, true, true);
        recover_fast_bytes.fetch_add(given, std::memory_order_relaxed);
        got += given;
    }
    if (got < bytes) got += PoolReserveGive(bytes - got); // (EglantinePS5: the pool reserve above its hard part)
    recover_fast_calls.fetch_add(1, std::memory_order_relaxed);
    if (got >= bytes) recover_fast_whole.fetch_add(1, std::memory_order_relaxed);
    return got;
}
// (EDEN_POOL_FRAME_MIB) A renderer's request, `freed` bytes gone back to the pool for it: true once the pool has what its allocation needs (the callers ask
// for 16 MiB more), with these blocks where it lacks some.
bool FrameKeepServe(std::size_t bytes, std::size_t freed) noexcept {
    constexpr std::size_t AskedOver = std::size_t{16} << 20;
    if (bytes <= AskedOver || FrameKeepTarget() == 0) return false;
    const std::size_t need = (bytes - AskedOver + SparseSlot - 1) / SparseSlot * SparseSlot + SparseSlot, have = PoolFreePieces();
    if (have >= need) { // (what came back just now; an allocation the pool had room for needs something else)
        if (freed == 0) return false;
        frame_keep_there.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const std::size_t given = FrameKeepGive(need - have, true);
    if (given == 0) {
        frame_keep_short.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    frame_keep_given.fetch_add(given, std::memory_order_relaxed);
    frame_keep_served.fetch_add(1, std::memory_order_relaxed);
    return true;
}
#endif
} // namespace
extern "C" std::size_t eden_memory_recover(std::size_t bytes) noexcept {
    const std::uint64_t t0 = SwapNow();
    std::size_t freed = 0;
#ifdef PS5_NATIVE
    freed = RecoverFast(bytes);
    if (freed < bytes && FrameKeepServe(bytes, freed)) return std::max(freed, SparseSlot); // (EDEN_POOL_FRAME_MIB)
    if (t0 - recover_frame_last > 33'000'000ull) recover_frame_spent = 0; // (EDEN_RECOVER_FRAME_MS)
#endif
    // (The alive record: the slow path only, begun and ended, so a process ended inside it shows.)
    const bool slow = freed < bytes;
    if (slow && &eden_alive_note != nullptr) eden_alive_note(2, "recover_begin bytes", bytes, 0);
    bool gave_up = false;
#ifdef PS5_NATIVE
    if (freed < bytes && RecoverWindowUsedUp()) { // (EglantinePS5, EDEN_RECOVER_WINDOW_MS)
        gave_up = true;
        recover_window_refused.fetch_add(1, std::memory_order_relaxed);
        if (freed == 0 && &eden_radv_private_radv_ps5_eden_trim != nullptr)
            freed += static_cast<std::size_t>(eden_radv_private_radv_ps5_eden_trim(bytes));
        if (freed < bytes) freed += GiveBackIdleBlocks(bytes - freed, false, true);
    }
#endif
    bool enough = false;
    if (freed < bytes && !gave_up) {
#ifdef PS5_NATIVE
        recover_whole = bytes; // (EDEN_PACK_APART)
        recover_enough = false;
#endif
        freed += RecoverMemory(bytes - freed, true);
#ifdef PS5_NATIVE
        enough = std::exchange(recover_enough, false);
        recover_whole = 0;
        if (enough) freed = std::max(freed, SparseSlot); // (never 0: that says there is nothing to try again for)
        else if (freed < bytes) recover_window_spent.fetch_add(SwapNow() - t0, std::memory_order_relaxed);
#endif
    }
    if (freed < bytes && !enough && &eden_heap_trim != nullptr) freed += eden_heap_trim();
    const std::uint64_t took = SwapNow() - t0;
#ifdef PS5_NATIVE
    recover_frame_spent += took, recover_frame_last = t0 + took; // (EDEN_RECOVER_FRAME_MS)
#endif
    if (slow && &eden_alive_note != nullptr) eden_alive_note(2, "recover_done freed us", freed, took / 1000);
    recover_wait_calls.fetch_add(1, std::memory_order_relaxed);
    recover_wait_ns.fetch_add(took, std::memory_order_relaxed);
    std::uint64_t longest = recover_wait_max.load(std::memory_order_relaxed);
    while (took > longest && !recover_wait_max.compare_exchange_weak(longest, took, std::memory_order_relaxed)) {
    }
    if (took >= 100'000'000 && &eden_heap_scratch_pin_report != nullptr)
        eden_heap_scratch_pin_report("an eden_memory_recover of 100 ms or more");
    return freed;
}
// (EglantinePS5) For the renderer's freeze note (vka_perf.c, DM_VK_FREEZE_NOTE_MS): what the memory service is at now. No lock taken.
// (Also in the watchdog's report of a hang: EDEN_HANG_MEMORY, headless/hang_stacks.h.) Threads by the name they gave themselves (eden_thread_label), else their pthread_t.
extern "C" [[gnu::weak]] int eden_thread_label(unsigned long long thread, char* out, std::size_t size);
#ifdef PS5_NATIVE
extern "C" [[gnu::weak]] void eden_direct_lock_state(unsigned long long out[8]); // src/direct_memory.c
#endif
extern "C" void eden_memory_waits(char* out, std::size_t size) noexcept {
    const std::uint64_t now = SwapNow(), since = pack_held_since.load(std::memory_order_acquire);
    const auto ms = [now](std::uint64_t from) noexcept { return (unsigned long long)(from != 0 && now > from ? (now - from) / 1'000'000 : 0); };
    std::size_t used = 0;
    const auto add = [&](const char* format, auto... values) noexcept {
        if (used + 1 >= size) return;
        const int length = std::snprintf(out + used, size - used, format, values...);
        if (length > 0) used = std::min(used + static_cast<std::size_t>(length), size - 1);
    };
    struct Label {
        char text[40];
        explicit Label(unsigned long long thread) noexcept {
            if (&eden_thread_label == nullptr || !eden_thread_label(thread, text, sizeof(text))) std::snprintf(text, sizeof(text), "thread %llx", thread);
        }
    };
    if (size != 0) out[0] = 0;
    const char* const by = pack_held_by.load(std::memory_order_relaxed);
    if (since != 0 && by != nullptr)
        add("the packing lock: %s has it as %s (%llu MiB) for %llu ms, %d wait; ", Label{pack_held_thread.load(std::memory_order_relaxed)}.text, by,
            (unsigned long long)(pack_held_bytes.load(std::memory_order_relaxed) >> 20), ms(since), pack_waiters.load(std::memory_order_relaxed));
    else
        add("the packing lock: no request or pass has it, %d wait; ", pack_waiters.load(std::memory_order_relaxed));
    for (const RequestNote& note : request_notes)
        if (const unsigned long long thread = note.thread.load(std::memory_order_acquire); thread != 0)
            add("%s as %s asks %llu MiB: %s for %llu ms; ", Label{thread}.text, note.as.load(std::memory_order_relaxed),
                (unsigned long long)(note.bytes.load(std::memory_order_relaxed) >> 20), note.at.load(std::memory_order_relaxed), ms(note.since.load(std::memory_order_relaxed)));
#ifdef PS5_NATIVE
    if (&eden_direct_lock_state != nullptr) {
        unsigned long long locks[8]{};
        eden_direct_lock_state(locks);
        for (int i = 0; i < 2; ++i)
            if (locks[i * 3] != 0 || locks[i * 3 + 2] != 0)
                add("the pool's %s lock: %s for %llu ms, %llu wait; ", i == 0 ? "top" : "reserve", locks[i * 3] != 0 ? Label{locks[i * 3]}.text : "nobody",
                    locks[i * 3 + 1] / 1'000'000, locks[i * 3 + 2]);
        add("the pool's locks so far: %llu sleeps, longest wait %llu ms; ", locks[6], locks[7] / 1'000'000);
    }
#endif
    const unsigned job = swap_job.state.load(std::memory_order_acquire);
    add("the store's writer: %s for %llu ms, slot sent last %lld, %s; ", job == SwapJobPosted ? "writing" : job == SwapJobDone ? "done, not settled" : "idle",
        job != SwapJobIdle ? ms(swap_job.began_ns.load(std::memory_order_relaxed)) : 0, (long long)slot_sent_now.load(std::memory_order_relaxed),
        swap_state.load(std::memory_order_relaxed) == 1 ? "store on" : swap_state.load(std::memory_order_relaxed) == 2 ? "store off" : "store not opened");
    add("store writes so far %llu MiB in %llu ms, store reads under way %d; pool pieces free %zu MiB",
        (unsigned long long)(swap_written.load(std::memory_order_relaxed) >> 20), (unsigned long long)(swap_write_ns.load(std::memory_order_relaxed) / 1'000'000),
        int(swap_reads_busy.load(std::memory_order_relaxed)), PoolFreePieces() >> 20);
}
// A line for the kernel's log, whatever the app's own log files wait for.
extern "C" void eden_kernel_note(const char* line) noexcept { Note(line); }
// out: eden_memory_recover's calls and ns so far, and its longest call since the last read (reset).
extern "C" void eden_memory_recover_times(std::uint64_t out[3]) noexcept {
    out[0] = recover_wait_calls.load(std::memory_order_relaxed);
    out[1] = recover_wait_ns.load(std::memory_order_relaxed);
    out[2] = recover_wait_max.exchange(0, std::memory_order_relaxed);
}
// (measurement, vka_perf.c's per-second line) So far: units back in pinned slots, those that voided the slot's window regions, those beside the one
// asked for, looks at a pinned slot to free units, those that freed none, window regions voided for any reason.
// (EglantinePS5) Reads of the store for the guest's slots: how many, ns; of 50 ms and more: a write under way in the same file, in another
// file of the store, none (EDEN_SWAP_PARTS); the store's files. For the renderer's hitch report (vka_perf.c).
extern "C" void eden_swap_read_counts(unsigned long long out[6]) noexcept {
    out[0] = swap_in_preads.load(std::memory_order_relaxed);
    out[1] = swap_in_read_ns.load(std::memory_order_relaxed);
    for (unsigned k = 0; k < 3; ++k) out[2 + k] = swap_slow_reads[k].load(std::memory_order_relaxed);
    out[5] = std::max(1u, swap_parts.load(std::memory_order_relaxed));
}
extern "C" void eden_guest_unit_counts(unsigned long long out[6]) noexcept {
    const std::atomic<std::uint64_t>* const counts[6] = {&pin_backs, &pin_back_voids, &pin_back_next, &pin_free_looks, &pin_free_none, &aliases_dropped};
    for (int i = 0; i < 6; ++i) out[i] = counts[i]->load(std::memory_order_relaxed);
}
// (EglantinePS5, measurement) Cumulative: units pinned slots gave up, those back within 30 s (EDEN_CRAM_PIN_HOLD), slots left untouched as nothing of
// them packed, parts of window regions voided in place of whole ones (EDEN_CRAM_PIN_PARTS).
extern "C" void eden_guest_pin_counts(unsigned long long out[4]) noexcept {
#ifdef PS5_NATIVE
    out[0] = pin_given.load(std::memory_order_relaxed);
#else
    out[0] = 0;
#endif
    out[1] = pin_back_soon.load(std::memory_order_relaxed);
    out[2] = pin_ahead_none.load(std::memory_order_relaxed);
    out[3] = parts_voided.load(std::memory_order_relaxed);
}
// Never waits: for the heap, which may hold its growth lock while the scanner allocates.
extern "C" std::size_t eden_memory_recover_try(std::size_t bytes) noexcept {
    std::size_t freed = RecoverMemory(bytes, false);
#ifdef PS5_NATIVE
    if (freed == 0 && (freed = FrameKeepGive(bytes, false)) != 0) frame_keep_saved.fetch_add(1, std::memory_order_relaxed); // (EDEN_POOL_FRAME_MIB: nothing else is left)
#endif
    return freed;
}
// What the pool has free in 2 MiB pieces, as the keeper counted it within the last half second; 0
// when it has not (the largest free block is then above the keeper's mark, and says enough).
// headless/performance.cpp tells the graphics caches: the driver takes memory in such pieces
// (tools/patch-radv-pieces.py), so the largest free block alone understates what it can have. After
// PS5_Lichii's driver, whose budget and available memory "count the whole shared pool, in 2 MiB
// pieces" (docs/ps5/levers.md there).
// (EglantinePS5) Whether the pool reserve lacks blocks (KeepPoolReserve: 0 no, 1 yes, 2 down to its hard part) and how
// many bytes: the NVN direct renderer lets idle images go while it does (vka_tex.c, DM_VK_POOL_EVICT).
// (EglantinePS5) 3: a write of the guest's memory waits for a block, or did within EDEN_WRITE_EMERGENCY_HOLD_MS
// (WaitForBlock): at least EDEN_WRITE_EMERGENCY_EVICT_MIB (256) is wanted, from whatever is not drawn now.
extern "C" int eden_pool_pressure(unsigned long long* want) noexcept {
    const std::size_t lack = pool_lack.load(std::memory_order_relaxed);
    if (WriteEmergencyOn() && WriteEmergencyNow()) {
        static const std::size_t evict = EnvOr("EDEN_WRITE_EMERGENCY_EVICT_MIB", 256) << 20;
        if (want != nullptr) *want = std::max(lack, evict);
        return 3;
    }
    // (EglantinePS5) Memory made ready early (ReclaimEarlyLook): what is ready lacks of its high mark is wanted too,
    // whatever the pool reserve alone holds (the guest's reserve may be the one that is empty).
    const std::size_t early = reclaim_effort.load(std::memory_order_relaxed) != 0 ? reclaim_want.load(std::memory_order_relaxed) : 0;
    const int pressure = pool_pressure.load(std::memory_order_relaxed);
    if (want != nullptr) *want = std::max(lack, early);
    return pressure == 0 && early != 0 ? 1 : pressure;
}
// (EglantinePS5) A request of the app's own heap found no memory (headless/main.cpp, the new handler), which ended the
// session at once (std::bad_alloc: an adventure game at 418-429 s, a 1.3 MiB request of a shader compile thread, while
// the renderer still held render targets of the area before). The emergency a waiting guest write raises is raised for
// it: eden_pool_pressure answers 3 for EDEN_WRITE_EMERGENCY_HOLD_MS, so the renderer lets go of what is not drawn now
// at its next submission and between submissions, and the keeper's rounds give the driver's and the heap's free
// pieces back every 10 ms; the handler then tries the request again. Counted in EDEN_WRITE_EMERGENCY's line (heap=).
extern "C" void eden_memory_emergency_raise(void) noexcept {
    if (!WriteEmergencyOn()) return;
    static const std::uint64_t hold_ns = EnvOr("EDEN_WRITE_EMERGENCY_HOLD_MS", 3000) * 1'000'000ull;
    const std::uint64_t now = SwapNow();
    if (now >= write_emergency_until.load(std::memory_order_relaxed)) emergency_episodes.fetch_add(1, std::memory_order_relaxed);
    write_emergency_until.store(now + hold_ns, std::memory_order_relaxed);
    heap_emergencies.fetch_add(1, std::memory_order_relaxed);
    if (now - heap_emergency_last.exchange(now, std::memory_order_relaxed) > 3'000'000'000ull)
        heap_emergency_first.store(now, std::memory_order_relaxed);
}
// (EglantinePS5) For how long a request of the app's heap has waited for memory by now, in ms (at least 1); 0: none did within the
// last 3 s (one try takes up to ~0.7 s). The NVN direct renderer then lets go of idle textures it otherwise keeps
// (vka_tex.c, DM_VK_HEAP_RELIEF).
extern "C" unsigned eden_memory_emergency_heap(void) noexcept {
    const std::uint64_t last = heap_emergency_last.load(std::memory_order_relaxed);
    const std::uint64_t first = heap_emergency_first.load(std::memory_order_relaxed), now = SwapNow();
    if (last == 0 || now > last + 3'000'000'000ull) return 0;
    return now > first ? static_cast<unsigned>((now - first) / 1'000'000ull) + 1 : 1;
}
// (EglantinePS5) How hard memory is being made ready early, 0 (not at all) to 1000 (ReclaimEarlyLook): the NVN direct
// renderer lets idle images go sooner the higher it is (vka_tex.c, DM_VK_POOL_EVICT_EARLY_IDLE).
extern "C" int eden_pool_evict_effort(void) noexcept {
    return static_cast<int>(reclaim_effort.load(std::memory_order_relaxed));
}
extern "C" std::size_t eden_pool_free_pieces(void) noexcept {
#ifdef PS5_NATIVE
    const std::uint64_t seen = pool_free_seen_ns.load(std::memory_order_acquire);
    if (seen == 0) return 0;
    const std::uint64_t now = SwapNow();
    if (now < seen || now - seen <= 500'000'000ull) return pool_free_seen.load(std::memory_order_relaxed);
    // (EglantinePS5, EDEN_POOL_RECOUNT, default 0: 0, as before; headless/main.cpp sets 1 for an adventure game) The keeper's last count is old: either the largest free
    // block is above its mark again and says enough, or the keeper is held up (it packs, or writes to the swap store). Then
    // 0 made the caller take the largest block for all that is free: in run 371 at 412.9 s the renderer read 32 MiB with
    // ~350 in pieces. So the caller counts, one thread at a time and every 100 ms at most (a walk of the pool's regions).
    if (EnvOr("EDEN_POOL_RECOUNT", 0) == 0) return 0;
    static std::atomic<std::uint64_t> counted_ns{0};
    static std::atomic<std::size_t> counted{0};
    std::uint64_t last = counted_ns.load(std::memory_order_acquire);
    if (last == 0 || now - last >= 100'000'000ull) {
        const auto total = sceKernelGetDirectMemorySize();
        std::int64_t start = 0;
        std::size_t largest = 0;
        if (total <= 0 || &sceKernelAvailableDirectMemorySize == nullptr ||
            sceKernelAvailableDirectMemorySize(0, total, SparseSlot, &start, &largest) != 0 || largest >= KeepFreeMark())
            return 0;
        if (counted_ns.compare_exchange_strong(last, now, std::memory_order_acq_rel))
            counted.store(PoolFreePieces(), std::memory_order_relaxed);
    }
    return counted.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}
// The pool's free 2 MiB pieces counted now, for EDEN_POOL_OWNERS (a walk of its regions; 0: not known).
extern "C" std::size_t eden_pool_free_walk(void) noexcept {
#ifdef PS5_NATIVE
    return PoolFreePieces();
#else
    return 0;
#endif
}
// The swap store as numbers, for the crash report (a signal handler: plain reads, no lock): MiB it
// holds, MiB it may hold, MiB written this session, slots the budget refused, slots its size
// refused. Returns 0 while it is not opened, 1 when it is on, 2 when it is off.
extern "C" int eden_swap_numbers(unsigned long long numbers[5]) noexcept {
    numbers[0] = std::uint64_t{swap_count} * SwapUnit >> 20;
    numbers[1] = std::uint64_t{swap_limit} * SwapUnit >> 20;
    numbers[2] = swap_written.load(std::memory_order_relaxed) >> 20;
    numbers[3] = swap_denied_rate.load(std::memory_order_relaxed);
    numbers[4] = swap_full.load(std::memory_order_relaxed);
    return swap_state.load(std::memory_order_relaxed);
}


