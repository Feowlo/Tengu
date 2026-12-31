// SPDX-License-Identifier: GPL-3.0-or-later
// service.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The service's life: is it possible here (ServiceAvailable), start, stop, the scanner's loop; the blocks kept idle given back to the pool.
// Owns: nothing but the order of things: a stop ends the threads first, then waits for whoever holds pack_mutex, then drops the tables.
// Lock: scanner_mutex for the loop's sleep; sparse_mutex (memory_pages.cpp) in the self-test.
// Called by: memory_pages.cpp (ServiceStart, ServiceStop, ReleaseServiceBlocks).

#ifdef PS5_NATIVE
// EDEN_CRAM_STORE_TIGHT: what the store's data is and what holds it.
void WasteReport() noexcept {
    if (!StoreTightOn()) return;
    char line[200];
    const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM_STORE_TIGHT data=%lluMiB in blocks=%zuMiB (of units=%zuMiB) moved so far=%lluMiB\n",
        static_cast<unsigned long long>(packed_bytes.load(std::memory_order_relaxed) >> 20),
        (store_held.load(std::memory_order_relaxed) + store_units_held.load(std::memory_order_relaxed)) >> 20,
        store_units_held.load(std::memory_order_relaxed) >> 20, static_cast<unsigned long long>(store_compacted.load(std::memory_order_relaxed) >> 20));
    if (length > 0) Report(line);
}
#endif
void ScannerLoop(SparseRange* range) {
    if (eden_cpu_seconds_label) eden_cpu_seconds_label("cram-scan");  // (EglantinePS5: headless/cpu_seconds.cpp)
    auto next_report = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    std::unique_lock lock{scanner_mutex};
    const auto look = [&] { // (EglantinePS5, EDEN_CRAM_PIN_CHECK, EDEN_CRAM_PIN_UNITS)
        if (PinCheck() || (PinLevel() != 0 && WasteOn())) PinLook(*range);
    };
    while (!scanner_stop) {
        // Every 20 s; every 5 s while packing has a short pool to answer (the game grows ~10 MiB/s).
        const bool hurry = PackEnabled() && !pack_refused.load(std::memory_order_relaxed) && PoolShortForPacking();
        // While the pool is not short it is looked at every 2 s (one system call), and the pass comes
        // at once when it runs short: a race load takes 1.5 GB within seconds, and the slots nothing
        // touches have to be found (Idle slots) before the memory is asked back.
        const int seconds = !hurry ? 20 : 5;
        for (int waited = 0; waited < seconds && !scanner_stop; waited += 2) {
            scanner_wake.wait_for(lock, std::chrono::seconds(std::min(2, seconds - waited)), [] { return scanner_stop; });
#ifdef PS5_NATIVE
            // (EDEN_CRAM_PIN_PLENTY_MIB: the pool fell under the mark: a look now, not up to 30 s later)
            if (!scanner_stop && pin_kept.load(std::memory_order_relaxed) != 0) (void)PinPlentyLook();
#endif
            if ((pin_look_at != 0 || pin_catch_up.load(std::memory_order_relaxed)) && !scanner_stop) { // (EglantinePS5, EDEN_CRAM_PIN_PACE: the look's next slice)
                lock.unlock();
                look();
                // (what was kept goes now: a few slices in a row, a quarter of a second apart)
                for (int more = 0; more < 4 && pin_look_at != 0 && pin_catch_up.load(std::memory_order_relaxed); ++more) {
                    const timespec pause{0, 250'000'000};
                    nanosleep(&pause, nullptr);
                    look();
                }
                lock.lock();
            }
            if (!hurry && !scanner_stop && PackEnabled() && !pack_refused.load(std::memory_order_relaxed) && PoolShortForPacking())
                break;
        }
        if (scanner_stop) break;
        lock.unlock();
        if (scan_requested.load(std::memory_order_relaxed)) ScanPass(*range);
        if (MemRoomOn()) MemRoomReport(*range); // (EglantinePS5, EDEN_MEM_ROOM)
        WasteLook();
        look();
        if (std::chrono::steady_clock::now() >= next_report) {
#ifdef PS5_NATIVE
            WasteReport();
#endif
            ServiceReport(*range, "now");
            next_report = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        }
        lock.lock();
    }
}

// Once: does a write to a slot that shows the zero block come back here, with its address, and
// resume? A refusal keeps the guest's memory committed when it is handed out, as before.
bool ServiceAvailable() noexcept {
    int state = service_state.load(std::memory_order_acquire);
    if (state != 0) return state == 1;
    const char* step = "ok";
    long long fault_ns = -1;
    void* base = nullptr;
    if (!SparseAvailable()) step = "sparse";
    else if (!InstallServiceSignal()) step = "install";
    else if ((base = NewSparseRange(2 * SparseSlot, false)) == nullptr) step = "reserve";
    if (base != nullptr) {
        SparseRange* range = nullptr;
        {
            const std::lock_guard lock{sparse_mutex};
            range = SparseRangeOf(reinterpret_cast<std::uintptr_t>(base));
        }
        if (range == nullptr || !AddStates(*range)) {
            step = "states";
        } else {
            probe_range.store(range, std::memory_order_release);
            auto* word = reinterpret_cast<volatile std::uint64_t*>(static_cast<std::uint8_t*>(base) + SparseSlot + 64);
            const auto before = counters.faults.load(std::memory_order_relaxed);
            probe_expected.store(reinterpret_cast<std::uintptr_t>(word), std::memory_order_release);
            const auto start = std::chrono::steady_clock::now();
            *word = 0x5a17ed5a17ed5a17ull; // faults once: the slot shows the zero block
            fault_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
            probe_expected.store(0, std::memory_order_release);
            if (*word != 0x5a17ed5a17ed5a17ull) step = "value";
            else if (counters.faults.load(std::memory_order_relaxed) != before + 1) step = "fault-count";
            else if (probe_mismatch.load(std::memory_order_relaxed)) step = "fault-address";
            else if (SlotState(*range, 1) != SlotOwn || SlotState(*range, 0) != SlotZero) step = "state";
            else {
                // Back to the zero block, then written again: a slot comes and goes.
                LockSlot(*range, 1);
                ReturnSlot(*range, 1);
                UnlockSlot(*range, 1, SlotZero);
                if (*word != 0) step = "return";
                else {
                    *word = 7;
                    if (*word != 7 || SlotState(*range, 1) != SlotOwn) step = "again";
                }
            }
            if (std::strcmp(step, "ok") == 0) {
                // Fenced and unfenced: read while fenced, written after.
                const std::uintptr_t at = SlotAddress(*range, 1);
                Fence(at);
                if (*word != 7) step = "fence-read";
                Unfence(at);
                *word = 9;
                if (std::strcmp(step, "ok") == 0 && *word != 9) step = "unfence";
            }
            if (std::strcmp(step, "ok") == 0) {
                // Idle: no access until a read wakes it, with its data as it was, writable again.
                LockSlot(*range, 1);
                const bool idle = MakeIdle(*range, 1, 0);
                UnlockSlot(*range, 1, idle ? SlotIdle : SlotOwn);
                const auto before_wake = counters.faults.load(std::memory_order_relaxed);
                if (!idle) step = "idle";
                else if (*word != 9) step = "idle-read";
                else if (SlotState(*range, 1) != SlotOwn || counters.faults.load(std::memory_order_relaxed) != before_wake + 1)
                    step = "idle-wake";
                else {
                    *word = 9; // written again without a fault
                    if (counters.faults.load(std::memory_order_relaxed) != before_wake + 1) step = "idle-write";
                }
            }
            if (std::strcmp(step, "ok") == 0) {
                // Two slots of the same bytes: one block, then copied apart by a write, then the last
                // one takes the block back.
                auto* other = reinterpret_cast<volatile std::uint64_t*>(static_cast<std::uint8_t*>(base) + 64);
                *other = 9;
                const bool shared = ScanShare(*range, 1, 0);
#ifdef PS5_NATIVE
                if (!shared || SlotState(*range, 0) != SlotShared || SlotState(*range, 1) != SlotShared) step = "share";
                else if (*other != 9 || *word != 9) step = "share-read";
                else {
                    *other = 10; // a copy of its own
                    if (*other != 10 || *word != 9 || SlotState(*range, 0) != SlotOwn) step = "share-copy";
                    else {
                        *word = 11; // the last one: the block is its own again
                        if (*word != 11 || *other != 10 || SlotState(*range, 1) != SlotOwn) step = "share-last";
                    }
                }
#else
                if (shared) step = "share-host";
#endif
            }
            if (std::strcmp(step, "ok") == 0) {
                // Slot 1 with one page of data at page 3: Fine (one 16 KiB page kept), read in place,
                // then a write makes it whole again with every byte where it was.
                LockSlot(*range, 1);
                if (SlotState(*range, 1) != SlotZero) ReturnSlot(*range, 1);
                UnlockSlot(*range, 1, SlotZero);
                auto* page3 = reinterpret_cast<volatile std::uint64_t*>(static_cast<std::uint8_t*>(base) + SparseSlot + 3 * FinePage + 8);
                *page3 = 0x0f1e2d3c4b5a6978ull;
                const auto held = guest_committed.load(std::memory_order_relaxed);
                if (!ScanFine(*range, 1) || SlotState(*range, 1) != SlotFine) step = "fine";
                else if (*page3 != 0x0f1e2d3c4b5a6978ull || *word != 0) step = "fine-read";
                else if (held - guest_committed.load(std::memory_order_relaxed) != SparseSlot - FinePage) step = "fine-held";
                else {
                    *word = 13; // page 0: the slot is whole again
                    if (*word != 13 || *page3 != 0x0f1e2d3c4b5a6978ull || SlotState(*range, 1) != SlotOwn ||
                        (range->fine[1] & 0xf00) == 0)
                        step = "fine-write";
                }
            }
            for (std::size_t slot = 0; slot < 2; ++slot)
                if (SlotState(*range, slot) != SlotZero) {
                    LockSlot(*range, slot);
                    ReturnSlot(*range, slot);
                    UnlockSlot(*range, slot, SlotZero);
                }
            probe_range.store(nullptr, std::memory_order_release);
        }
        FreeSparsePages(base, 2 * SparseSlot);
    }
    ResetCounters();
    const bool ok = std::strcmp(step, "ok") == 0;
    service_refused = step;
    char line[128];
    const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM_CHECK ok=%d step=%s fault_ns=%lld\n", ok ? 1 : 0,
                                     step, fault_ns);
    if (length > 0) Report(line);
    service_state.store(ok ? 1 : 2, std::memory_order_release);
    return ok;
}

// The guest range starts being a service (when the platform passed the check).
void ServiceStart(SparseRange& range) noexcept {
    if (!service_requested.load(std::memory_order_relaxed) || !ServiceAvailable() || !AddStates(range)) {
        char line[96];
        const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM off: %s\n",
                                         !service_requested.load() ? "switched-off" : service_refused);
        if (length > 0) Report(line);
        return;
    }
    ResetCounters();
    range.promote = true;
#ifdef PS5_NATIVE
    FillReserve(ReserveAtStart);
#endif
    service_range.store(&range, std::memory_order_release);
    Eden::Fastmem::guest_write_fault.store(&HandleGuestWriteFault, std::memory_order_release);
    {
        const std::lock_guard lock{scanner_mutex};
        scanner_stop = false;
    }
    scanner = std::thread(ScannerLoop, &range);
#ifdef PS5_NATIVE
    keeper = std::thread(ReserveKeeper);
    SwapWriterStart(); // (EglantinePS5: from this thread, not one that records frames, whose priority and CPUs it would have)
    PrefetchStart(); // (EglantinePS5, EDEN_SWAP_PREFETCH)
    AheadStart(); // (EglantinePS5, EDEN_CRAM_AHEAD)
#endif
    char line[128];
    const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM on: scan=%d dedup=%d fine=%d reserve=%zuMiB\n",
                                     scan_requested.load() ? 1 : 0, dedup_requested.load() ? 1 : 0,
                                     fine_requested.load() ? 1 : 0,
                                     reserve_count.load() * (SparseSlot >> 20));
    if (length > 0) Report(line);
}

void PoolReserveStop() noexcept; // (EglantinePS5) below
void ServiceStop(SparseRange& range) noexcept {
    if (service_range.load(std::memory_order_acquire) != &range) return;
    {
        const std::lock_guard lock{scanner_mutex};
        scanner_stop = true;
    }
    scanner_wake.notify_all();
    if (scanner.joinable()) scanner.join();
#ifdef PS5_NATIVE
    if (keeper.joinable()) keeper.join();
    PrefetchStop(); // (EglantinePS5, EDEN_SWAP_PREFETCH)
    AheadStop(); // (EglantinePS5, EDEN_CRAM_AHEAD)
#endif
    ServiceReport(range, "end");
    MeasureFinePages(range);
    service_range.store(nullptr, std::memory_order_release);
    waste_on.store(false, std::memory_order_relaxed); // (the next game's own)
    // A request for memory that is at the range's slots now (the driver's or the heap's, on a thread
    // of its own) holds pack_mutex: it is waited for here, and those that come later find no range
    // (RecoverMemory). The tables it reads go after this (ReleaseServiceBlocks).
    if (!holding_pack) {
        const std::lock_guard pack_lock{pack_mutex};
    }
    // Packed data goes with the range (ReleaseServiceBlocks drops what is still packed after this).
#ifdef PS5_NATIVE
    EmptyReserve();
    PoolReserveStop(); // (EglantinePS5) the pool reserve too (its keeper has stopped above)
#endif
}

// What a guest range keeps when it is given back: each block once, shared ones too.
void ReleaseServiceBlocks(SparseRange& range) noexcept {
#ifdef PS5_NATIVE
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        DropSlotAliases(range, slot);
        const auto state = SlotState(range, slot) == SlotHoled ? static_cast<std::uint8_t>(SlotOwn) : SlotState(range, slot);
        if (PinTable* const pins = pin_table.load(std::memory_order_acquire); pins != nullptr && range.guest && slot < view_pin_slots)
            pins->marks[slot].store(0, std::memory_order_relaxed);
        if (range.guest && slot < settled_slots && settled[slot] != 0) { // (its own pin; a view's goes with the view)
            settled[slot] = 0;
            view_pins.load(std::memory_order_acquire)[slot].fetch_sub(1, std::memory_order_acq_rel);
            settled_now.fetch_sub(1, std::memory_order_relaxed);
        }
        if (state == SlotFine) {
            const std::size_t kept = FineKept(range, slot);
            if (kept != 0 && sceKernelReleaseDirectMemory(range.physical[slot], kept * FinePage) != 0) std::abort();
            guest_committed.fetch_sub(kept * FinePage, std::memory_order_relaxed);
        } else if (state == SlotOwn || state == SlotIdle || state == SlotClean) {
            if (state != SlotOwn && range.guest) ForgetPacked(slot); // (guest_range is cleared by now)
            if (sceKernelReleaseDirectMemory(range.physical[slot], SparseSlot) != 0) std::abort();
        } else if (state == SlotPacked) {
            ForgetPacked(slot);
        } else if (state == SlotShared && UnshareBlock(range.physical[slot]) == 0) {
            if (sceKernelReleaseDirectMemory(range.physical[slot], SparseSlot) != 0) std::abort();
            guest_committed.fetch_sub(SparseSlot, std::memory_order_relaxed);
        }
        if (state == SlotOwn || state == SlotIdle || state == SlotClean) guest_committed.fetch_sub(SparseSlot, std::memory_order_relaxed);
        range.owned[slot].store(false, std::memory_order_relaxed);
    }
    if (&range == guest_range.load(std::memory_order_acquire) || service_range.load(std::memory_order_acquire) == nullptr) {
        store_current = StoreBlocks; // every packed slot was forgotten above: all blocks go back
        StoreReclaim();
        delete[] packed_slots.exchange(nullptr, std::memory_order_acq_rel);
        cold_hash.clear();
        cold_since.clear();
        pack_times.clear();
        // (The swap store stays as it is, open: its slots are found by their contents, by the next
        // game of this session and by later sessions.)
        swap_slots.store(0, std::memory_order_relaxed);
        swap_ref_slots = 0;
        delete[] std::exchange(swap_units, nullptr);
        delete[] std::exchange(swap_absent, nullptr);
        delete[] std::exchange(idle_since, nullptr);
        delete[] std::exchange(touch_since, nullptr);
        delete[] std::exchange(touch_times, nullptr);
        delete[] std::exchange(pack_raw, nullptr);
        delete[] std::exchange(swap_rewritten, nullptr);
        delete[] std::exchange(rewrite_noted, nullptr);
        delete[] std::exchange(swap_age_class, nullptr);
        delete[] std::exchange(unit_slots, nullptr);
        delete[] std::exchange(unit_bytes, nullptr);
        delete[] std::exchange(unit_poor, nullptr);
    }
#else
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        if (SlotState(range, slot) == SlotOwn) guest_committed.fetch_sub(SparseSlot, std::memory_order_relaxed);
        if (SlotState(range, slot) == SlotFine) guest_committed.fetch_sub(FineKept(range, slot) * FinePage, std::memory_order_relaxed);
        range.owned[slot].store(false, std::memory_order_relaxed);
    }
#endif
}
} // namespace

// (EglantinePS5) The pool reserve: 2 MiB blocks of direct memory held aside by the keeper (src/direct_memory.c, "The
// pool reserve"; KeepPoolReserve below). Weak: absent in the host checks that build this file alone.
#ifdef PS5_NATIVE
extern "C" [[gnu::weak]] std::size_t eden_pool_reserve_held(void);
extern "C" [[gnu::weak]] std::size_t eden_pool_reserve_fill(std::size_t want);
extern "C" [[gnu::weak]] std::size_t eden_pool_reserve_give(std::size_t bytes, std::size_t keep);
extern "C" [[gnu::weak]] void eden_pool_reserve_stats(unsigned long long out[8]);
extern "C" [[gnu::weak]] unsigned long long eden_pool_reserve_refused_at(void);
extern "C" [[gnu::weak]] void eden_pool_reserve_set_hard(std::size_t bytes);
#endif
// (headless/heap_arenas.inc: the heap's empty pieces back to the pool; also declared below)
extern "C" [[gnu::weak]] std::size_t eden_heap_trim(void);
namespace {
// The reserve's hard part (bytes; set by the keeper each time it looks): only an allocation the pool refused takes it.
std::atomic<std::size_t> pool_reserve_hard{0};
std::atomic<std::uint64_t> pool_reserve_requests{0}, pool_reserve_request_bytes{0};
// A request for memory (RecoverFast, RecoverMemory but the keeper's own) takes the reserve's blocks above its hard
// part before anything that costs: no lock to wait for, no packing, no write to the swap store. The keeper makes them
// up from what costs nothing (KeepPoolReserve).
std::size_t PoolReserveGive(std::size_t bytes) noexcept {
#ifdef PS5_NATIVE
    if (bytes == 0 || &eden_pool_reserve_give == nullptr) return 0;
    const std::size_t given = eden_pool_reserve_give(bytes, pool_reserve_hard.load(std::memory_order_relaxed));
    if (given != 0) {
        pool_reserve_requests.fetch_add(1, std::memory_order_relaxed);
        pool_reserve_request_bytes.fetch_add(given, std::memory_order_relaxed);
    }
    return given;
#else
    (void)bytes;
    return 0;
#endif
}
} // namespace

// The driver ran out of device memory (vulkan_memory_allocator.cpp): packs the coldest slots now,
// those unwritten for 10 s or more, until `bytes` went back. Returns what went back.
std::atomic<std::uint64_t> recover_calls{0}, recovered_bytes{0};
namespace {
#ifdef PS5_NATIVE
// The last resort of RecoverMemory: blocks the service holds idle (kept for unpacking, then the
// guest's reserve) go back to the pool. Late in a long session without Pro memory the heap and
// the JIT were refused their next piece and the app ended, while 768 MiB sat in these two; a
// guest write or unpack that later finds the pool empty asks for packing as before.
// `renderer`: for an image or a buffer: EDEN_CRAM_BORROW_KEEP_MIB of the lent blocks stay with the readers.
std::size_t GiveBackIdleBlocks(std::size_t bytes, bool quiet = false, bool renderer = false) noexcept {
    std::size_t freed = BorrowGive(bytes, renderer ? BorrowKeep() : 0); // (EglantinePS5, EDEN_CRAM_BORROW_MIB: they cost the least)
    while (freed < bytes) {
        std::int64_t physical = -1;
        Spin(unpack_keep_lock);
        if (const std::size_t count = unpack_keep_count.load(std::memory_order_relaxed); count > 0) {
            physical = unpack_keep[count - 1];
            unpack_keep_count.store(count - 1, std::memory_order_relaxed);
        }
        unpack_keep_lock.clear(std::memory_order_release);
        if (physical < 0) {
            // (EglantinePS5: but the part kept for the guest's writes, EDEN_CRAM_WRITE_RESERVE_MIB. Given back here even
            // for a waiting write, the heap or the driver took them from the pool before the write did.)
            Spin(reserve_lock);
            if (const std::size_t count = reserve_count.load(std::memory_order_relaxed); count > WriteReserveBlocks()) {
                physical = reserve[count - 1];
                reserve_count.store(count - 1, std::memory_order_relaxed);
            }
            reserve_lock.clear(std::memory_order_release);
        }
        if (physical < 0) break;
        if (sceKernelReleaseDirectMemory(physical, SparseSlot) != 0) std::abort();
        freed += SparseSlot;
    }
    if (freed != 0) {
        reserve_hold_ns.store(SwapNow() + 2'000'000'000ull, std::memory_order_relaxed);
        idle_given_back.fetch_add(freed, std::memory_order_relaxed);
        if (idle_give_back_calls.fetch_add(1, std::memory_order_relaxed) < 24 && !quiet) {
            char line[96];
            const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM idle blocks given back: %zu MiB\n", freed >> 20);
            if (length > 0) Report(line);
        }
    }
    return freed;
}
#endif
#ifdef PS5_NATIVE
// (EglantinePS5) The driver's trim for the keeper's thread, a few granules a call (EDEN_RECLAIM_TRIM_SLICE_MIB, 8).
// The trim holds the driver's lock, which every bind of an image or buffer takes on the thread that records the
// frame, across two system calls a granule (the zero block mapped in its place, its memory released): asked for
// 64 MiB at once, as the keeper did five times a second, that is 32 granules in one hold. A request after a failed
// allocation still asks for all it needs at once. With EDEN_RECLAIM_EARLY=0: one call, as before.
std::atomic<std::uint64_t> reclaim_trim_slices{0}, reclaim_trim_slice_max_ns{0};
std::size_t DriverTrimSliced(std::size_t bytes) noexcept {
    if (&eden_radv_private_radv_ps5_eden_trim == nullptr) return 0;
    if (!reclaim_early_on.load(std::memory_order_relaxed))
        return static_cast<std::size_t>(eden_radv_private_radv_ps5_eden_trim(bytes));
    static const std::size_t slice = std::max<std::size_t>(EnvOr("EDEN_RECLAIM_TRIM_SLICE_MIB", 8), 2) << 20;
    std::size_t got = 0;
    while (got < bytes) {
        const std::size_t ask = std::min(slice, bytes - got);
        const std::uint64_t t0 = SwapNow();
        const std::size_t back = static_cast<std::size_t>(eden_radv_private_radv_ps5_eden_trim(ask));
        const std::uint64_t took = SwapNow() - t0;
        reclaim_trim_slices.fetch_add(1, std::memory_order_relaxed);
        if (took > reclaim_trim_slice_max_ns.load(std::memory_order_relaxed)) // (the keeper's thread only)
            reclaim_trim_slice_max_ns.store(took, std::memory_order_relaxed);
        got += back;
        if (back < ask) break; // nothing more now (or a bind holds the lock: the trim never waits)
    }
    return got;
}
#endif
std::atomic<std::uint64_t> recover_short{0};
void WasteLook() noexcept { // (the scanner's thread, every pass)
#ifdef PS5_NATIVE
    if (WasteOn()) return;
    static const bool set = std::getenv("EDEN_CRAM_PIN_UNITS") != nullptr || std::getenv("EDEN_CRAM_STORE_TIGHT") != nullptr;
    const std::size_t free = set ? 0 : PoolFreePieces(), below = EnvOr("EDEN_CRAM_PIN_BELOW_MIB", 2048) << 20;
    if (!set && free >= below) return;
    waste_on.store(true, std::memory_order_relaxed);
    char line[160];
    const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM_PIN_UNITS level=%u works from now on (%s, %zuMiB free)\n", PinLevel(),
                                     set ? "set" : "the pool is low", free >> 20);
    if (length > 0 && PinLevel() != 0) Report(line);
#endif
}
