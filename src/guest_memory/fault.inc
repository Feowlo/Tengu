// SPDX-License-Identifier: GPL-3.0-or-later
// fault.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Around the fault: whose range an address is in, the wait for a block when there is none (WaitForBlock), what others ask about a slot.
// Owns: the threads waiting for a block, the slots the GPU caches or reads (eden_guest_gpu_*).
// Lock: none held while it waits for a block, except the slot's by its caller.
// Called by: handler.inc; the renderer (eden_guest_gpu_cached, _gpu_source, _prefetch), file reads and the achievements (eden_guest_memory_*).

// ---- The fault ----
SparseRange* WriteRangeOf(std::uintptr_t address) noexcept {
    for (SparseRange* range : {service_range.load(std::memory_order_acquire), probe_range.load(std::memory_order_acquire)}) {
        if (range == nullptr || range->state == nullptr) continue;
        const auto begin = range->begin.load(std::memory_order_acquire);
        if (begin != 0 && address >= begin && address < range->end) return range;
    }
    return nullptr;
}
std::atomic<std::uintptr_t> probe_expected{0}; // the self-test's write, whatever si_addr says
std::atomic<bool> probe_mismatch{false};
} // namespace

#ifdef PS5_NATIVE
extern "C" const char __eden_text_start[] __attribute__((weak));
extern "C" const char __eden_text_end[] __attribute__((weak));
#endif

namespace {
// Who writes the slots that get promoted. A fault handler (ServiceSignal) reads the interrupted
// instruction's address and the first return address of the app's code above the stack pointer:
// a write by the emulated CPU has the JIT's entry point there, a write by the emulator itself the
// function that called the copy. The promotions are counted by that place (ServiceReport).
constexpr std::size_t WriterPcs = 4;
struct WriterSite {
    std::atomic<std::uintptr_t> key{0};
    std::uintptr_t pcs[WriterPcs]{};
    std::atomic<std::uint64_t> count{0};
};
constexpr std::size_t WriterSites = 512;
WriterSite writer_sites[WriterSites];
std::atomic<std::uint64_t> promotions_in_app_code{0}, promotions_elsewhere{0};
thread_local std::uintptr_t fault_pcs[WriterPcs] = {};
thread_local bool fault_in_app_code = false;

void NoteWriter() noexcept {
    (fault_in_app_code ? promotions_in_app_code : promotions_elsewhere).fetch_add(1, std::memory_order_relaxed);
    std::uintptr_t key = 0xCBF29CE484222325ull;
    for (const std::uintptr_t pc : fault_pcs) key = (key ^ pc) * 0x100000001B3ull;
    key |= 1;
    std::size_t at = static_cast<std::size_t>((key >> 12) % WriterSites);
    for (std::size_t probe = 0; probe < 16; ++probe, at = (at + 1) % WriterSites) {
        std::uintptr_t expected = 0;
        if (writer_sites[at].key.compare_exchange_strong(expected, key, std::memory_order_acq_rel)) {
            for (std::size_t i = 0; i < WriterPcs; ++i) writer_sites[at].pcs[i] = fault_pcs[i];
            writer_sites[at].count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (expected == key) {
            writer_sites[at].count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}
} // namespace

#ifdef PS5_NATIVE
// (EglantinePS5: src/direct_memory.c, the pool reserve; declared again with its keeper below)
extern "C" [[gnu::weak]] std::size_t eden_pool_reserve_give(std::size_t bytes, std::size_t keep);
#endif
namespace {
// Writers waiting for a block (WaitForBlock), and how many waits ended with one.
std::atomic<unsigned> memory_waiters{0};
std::atomic<std::uint64_t> memory_waits_won{0}, memory_waits_lost{0};

// No block was left for a written slot. Most of what the pool gives out is held by the graphics
// caches, which free what is not drawn once they see memory short (headless/performance.cpp reads
// eden_guest_memory_wanted, and while a writer waits the caches see no free memory at all). The
// game's own memory comes first: a large open-world game wrote 1.8 GB of new memory within 10 s
// after 23 minutes of play, faster than the caches free at the end of each frame, and the write
// that found no block ended the session. So the writer waits here, in its fault handler, and tries
// again every 20 ms for up to 2 s while the caches give memory back. Only then is it refused.
//
// (EglantinePS5) The write emergency (EDEN_WRITE_EMERGENCY, default 1; 0: as above, 2 s and nothing more). A 24 h
// soak of a racing game ended that way after 2 h 17 min: the swap store had been full for 40 minutes (it never
// writes a slot twice), the pool reserve was at 0, the heap had grown by 390 MiB, and the 2 s passed with nothing
// asked of anyone but the slots that pack. The write is the one taker that ends the session when it is refused,
// so while one waits, and for EDEN_WRITE_EMERGENCY_HOLD_MS (3000) after:
//   - eden_pool_pressure answers 3: the NVN direct renderer lets go of every image idle a few seconds
//     (vka_tex.c, DM_VK_POOL_EVICT_URGENT_IDLE), between submissions too (vka_worker.c);
//   - the keeper's thread, every 10 ms, asks the driver's trim and the heap's (it is not in the driver, which the
//     handler may be) and puts what comes back into the guest's reserve first (WriteEmergencyRound);
//   - the writer takes the pool reserve's hard part too, a block at a time;
//   - and it waits up to EDEN_CRAM_WRITE_WAIT_MS (15000: the driver's trim gives a granule back only
//     RADV_PS5_TRIM_QUARANTINE_MS, 10 s here, after its last image went) instead of 2 s. A stall, not an end.
// GiveBackIdleBlocks also leaves EDEN_CRAM_WRITE_RESERVE_MIB (16) of the guest's reserve to the guest's writes.
// EDEN_WRITE_EMERGENCY line with the scanner's report.
std::atomic<std::uint64_t> write_emergency_until{0}; // (SwapNow) pressure 3 until then
std::atomic<std::uint64_t> heap_emergency_first{0}, heap_emergency_last{0}; // (EglantinePS5) when a heap request began to wait, and last asked
std::atomic<std::uint64_t> heap_emergencies{0}; // (EglantinePS5) raised for a heap request that found no memory (eden_memory_emergency_raise)
std::atomic<std::uint64_t> emergency_wait_ns{0}, emergency_wait_max_ns{0}, emergency_hard_blocks{0}, emergency_rounds{0},
    emergency_driver_trimmed{0}, emergency_heap_trimmed{0}, emergency_episodes{0}, emergency_late_wins{0};
// (EglantinePS5) How long the waits were, for a soak to read: those of 50 ms, 250 ms and 1 s or more (each counted in
// every class it reaches; all of them: waits_won + refused), the longest since the last report line, and what the
// waiting writes' own requests brought back (RecoverMemory in the handler: slots nothing touches, packed or sent to the
// swap store). In normal play a wait should end within 50 ms.
std::atomic<std::uint64_t> emergency_waits_over[3], emergency_wait_recent_max_ns{0}, emergency_self_recovered{0};
bool WriteEmergencyOn() noexcept {
    static const bool on = EnvOr("EDEN_WRITE_EMERGENCY", 1) != 0;
    return on;
}
// (No clock is read while there is none: eden_pool_pressure asks once a frame.)
bool WriteEmergencyNow() noexcept {
    if (memory_waiters.load(std::memory_order_acquire) != 0) return true;
    const std::uint64_t until = write_emergency_until.load(std::memory_order_relaxed);
    return until != 0 && SwapNow() < until;
}
// Blocks of the guest's reserve that only the guest's writes take (GiveBackIdleBlocks leaves them).
std::size_t WriteReserveBlocks() noexcept {
    static const std::size_t blocks = WriteEmergencyOn() ? EnvOr("EDEN_CRAM_WRITE_RESERVE_MIB", 16) / (SparseSlot >> 20) : 0;
    return blocks;
}
std::size_t RecoverMemory(std::size_t bytes, bool wait, bool driver, int keeper) noexcept;
// (EglantinePS5) Memory made ready early (EDEN_RECLAIM_EARLY, default 1; 0: all as before): see "Memory made ready
// early" with the keeper's looks (ReclaimEarlyLook), which set these. Here, its part in a write's fault handler: a
// write that found no block takes the pool reserve's blocks first, down to EDEN_RECLAIM_WRITE_KEEP_MIB (32, at most
// the hard part; left to the heap's and the JIT's pieces and to thread stacks), before it counts as waiting at all.
// In a 4 h soak of a racing game 637 writes waited 22 ms each on average, packing two slots in their own handlers
// (self_recovered=2556MiB), and not one of them reached the reserve's blocks (hard_blocks=0: those came only after
// a round that brought nothing back), while the reserve held some in 85% of the report's samples. Each wait also began
// the write emergency, whose looks let go of every image idle 5-10 s (19 GiB over that run), drawn again later.
std::atomic<bool> reclaim_early_on{false};
std::atomic<std::size_t> reclaim_write_keep{0};
std::atomic<std::uint64_t> reclaim_write_blocks{0}, reclaim_write_lost{0};
// (The keeper's effort, 0: none to 1000: all of it, and what is ready, its marks and what it lacks of the high one.)
std::atomic<unsigned> reclaim_effort{0};
std::atomic<std::size_t> reclaim_ready{0}, reclaim_low{0}, reclaim_high{0}, reclaim_want{0};
template <typename Promote>
bool WaitForBlock(Promote&& promote) noexcept {
#ifdef PS5_NATIVE
    // (A spin lock and two system calls a block; another taker may have the block first: a few tries, then the wait.)
    if (reclaim_early_on.load(std::memory_order_relaxed) && &eden_pool_reserve_give != nullptr) {
        const std::size_t keep = reclaim_write_keep.load(std::memory_order_relaxed);
        for (unsigned tries = 0; tries < 4 && eden_pool_reserve_give(SparseSlot, keep) != 0; ++tries) {
            if (promote()) {
                reclaim_write_blocks.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            reclaim_write_lost.fetch_add(1, std::memory_order_relaxed);
        }
    }
#endif
    const bool emergency = WriteEmergencyOn();
    static const std::uint64_t hold_ns = EnvOr("EDEN_WRITE_EMERGENCY_HOLD_MS", 3000) * 1'000'000ull;
    static const std::uint64_t wait_ns = std::max<std::size_t>(EnvOr("EDEN_CRAM_WRITE_WAIT_MS", 15000), 100) * 1'000'000ull;
    const std::uint64_t limit = emergency ? wait_ns : 2'000'000'000ull;
    const std::uint64_t start = SwapNow();
    std::uint64_t now = start;
    if (emergency && now >= write_emergency_until.load(std::memory_order_relaxed)) emergency_episodes.fetch_add(1, std::memory_order_relaxed);
    memory_waiters.fetch_add(1, std::memory_order_acq_rel);
    bool ok = false;
    while (!ok && now - start < limit) {
        if (emergency) write_emergency_until.store(now + hold_ns, std::memory_order_relaxed);
        // Slots nothing touches give their blocks up first (packed, or to the swap store): without
        // waiting for a pass that is packing, and without the driver (this is a fault handler).
        std::size_t got = RecoverMemory(2 * SparseSlot, false, false, 0);
        emergency_self_recovered.fetch_add(got, std::memory_order_relaxed);
#ifdef PS5_NATIVE
        // (The pool reserve's hard part: a spin lock and a system call.)
        if (got == 0 && emergency && &eden_pool_reserve_give != nullptr && (got = eden_pool_reserve_give(SparseSlot, 0)) != 0)
            emergency_hard_blocks.fetch_add(1, std::memory_order_relaxed);
        if (got == 0 && (got = FrameKeepGive(SparseSlot, false)) != 0) frame_keep_saved.fetch_add(1, std::memory_order_relaxed); // (EDEN_POOL_FRAME_MIB)
#endif
        if (got == 0) {
            // (The keeper fills the guest's reserve every 10 ms meanwhile: looked at twice as often.)
            const timespec pause{0, emergency ? 5'000'000 : 20'000'000};
            nanosleep(&pause, nullptr);
        }
        ok = promote();
        now = SwapNow();
    }
    memory_waiters.fetch_sub(1, std::memory_order_acq_rel);
    (ok ? memory_waits_won : memory_waits_lost).fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t took = now - start;
    emergency_wait_ns.fetch_add(took, std::memory_order_relaxed);
    std::uint64_t longest = emergency_wait_max_ns.load(std::memory_order_relaxed);
    while (took > longest && !emergency_wait_max_ns.compare_exchange_weak(longest, took, std::memory_order_relaxed)) {
    }
    for (std::uint64_t recent = emergency_wait_recent_max_ns.load(std::memory_order_relaxed);
         took > recent && !emergency_wait_recent_max_ns.compare_exchange_weak(recent, took, std::memory_order_relaxed);) {
    }
    if (took >= 50'000'000ull) emergency_waits_over[0].fetch_add(1, std::memory_order_relaxed);
    if (took >= 250'000'000ull) emergency_waits_over[1].fetch_add(1, std::memory_order_relaxed);
    if (took >= 1'000'000'000ull) emergency_waits_over[2].fetch_add(1, std::memory_order_relaxed);
    if (ok && took >= 2'000'000'000ull) emergency_late_wins.fetch_add(1, std::memory_order_relaxed); // (refused before)
    if (emergency) write_emergency_until.store(now + hold_ns, std::memory_order_relaxed);
    if ((ok && took >= 1'000'000'000ull) && &eden_alive_note != nullptr) eden_alive_note(3, "cram_write_waited ms waiters", took / 1'000'000, memory_waiters.load(std::memory_order_relaxed));
    Note(ok ? "EDEN_CRAM a written slot waited for the graphics caches to give memory back, and got a block\n"
            : "EDEN_CRAM a written slot waited for memory to its limit and found no block\n");
    return ok;
}
} // namespace

// How many writes of the guest's memory are waiting for a block now (headless/performance.cpp):
// while any is, the graphics caches are told no memory is free.
// A page of the guest's memory the GPU's caches now hold (+1) or no longer hold (-1), from the core's
// device memory manager. Counted per slot; packing skips slots with any (PackSlot).
extern "C" void eden_guest_gpu_cached(const void* host, int delta) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr) return;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    const auto at = reinterpret_cast<std::uintptr_t>(host);
    if (at < begin || at >= range->end) return;
    auto* table = gpu_cached_table.load(std::memory_order_acquire);
    if (table == nullptr) {
        const std::size_t slots = (range->end - begin) / SparseSlot;
        auto* made = new (std::nothrow) std::atomic<std::int32_t>[slots]();
        if (made == nullptr) return;
        gpu_cached_slots = slots;
        if (gpu_cached_table.compare_exchange_strong(table, made, std::memory_order_acq_rel)) table = made;
        else delete[] made;
    }
    const std::size_t slot = (at - begin) / SparseSlot;
    if (slot < gpu_cached_slots) table[slot].fetch_add(delta, std::memory_order_acq_rel);
    // (EglantinePS5) A page mapped for the GPU while its slot is Idle, packed or in units would reach
    // the GPU with no access: a probe or pack under way finishes first (any later one sees the count,
    // GpuKeepsSlot), then the page is read once here, on the mapping thread, so the fault handler
    // brings it back before the GPU can read it.
    if (delta > 0) {
        if (range->state != nullptr && slot < (range->end - begin) / SparseSlot) {
            LockSlot(*range, slot);
            UnlockSlot(*range, slot, SlotState(*range, slot));
        }
        (void)*static_cast<const volatile std::uint8_t*>(host);
    }
}

// (EglantinePS5, EDEN_SWAP_GPU_KEEP: GpuSourceTable above) [host, host + bytes) of the guest's memory (its backing: what the
// renderer's dm_guest_run gives) is storage the renderer reads, now and again later: its slots are stamped. Any thread; never
// a fault handler (the table is made at the first call).
extern "C" void eden_guest_gpu_source(const void* host, std::size_t bytes) noexcept {
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    if (range == nullptr || bytes == 0 || GpuKeepMode() == 0) return;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed), end = range->end;
    const auto at = reinterpret_cast<std::uintptr_t>(host);
    if (at < begin || at >= end) return;
    const std::size_t slots = (end - begin) / SparseSlot;
    GpuSourceTable* table = gpu_source.load(std::memory_order_acquire);
    if (table == nullptr || table->begin != begin || table->slots != slots) {
        auto* const made = new (std::nothrow) GpuSourceTable{begin, slots, new (std::nothrow) std::atomic<std::uint32_t>[slots]()};
        if (made == nullptr) return;
        if (made->at == nullptr) {
            delete made;
            return;
        }
        // (The one before stays: a reader may hold it.)
        if (gpu_source.compare_exchange_strong(table, made, std::memory_order_acq_rel)) {
            table = made;
        } else {
            delete[] made->at;
            delete made;
        }
        if (table == nullptr || table->begin != begin) return;
    }
    const std::uint32_t now = std::max<std::uint32_t>(ColdNow(), 1);
    const std::size_t first = (at - begin) / SparseSlot;
    const std::size_t last = (std::min<std::uintptr_t>(at + bytes, end) - 1 - begin) / SparseSlot;
    for (std::size_t slot = first; slot <= last && slot < table->slots; ++slot)
        if (table->at[slot].load(std::memory_order_relaxed) != now) table->at[slot].store(now, std::memory_order_relaxed);
    gpu_source_calls.fetch_add(1, std::memory_order_relaxed);
}
// (EglantinePS5, EDEN_SWAP_PREFETCH: "Prefetch" above) The slots of [host, host + bytes) (the backing, as above) that have units
// in the swap store go to the prefetch threads. Returns how many were queued. Any thread.
extern "C" std::size_t eden_guest_prefetch(const void* host, std::size_t bytes) noexcept {
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    if (range == nullptr || bytes == 0 || !prefetch_ready.load(std::memory_order_acquire)) return 0;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed), end = range->end;
    const auto at = reinterpret_cast<std::uintptr_t>(host);
    if (at < begin || at >= end) return 0;
    const std::size_t first = (at - begin) / SparseSlot;
    const std::size_t last = (std::min<std::uintptr_t>(at + bytes, end) - 1 - begin) / SparseSlot;
    std::size_t queued = 0;
    for (std::size_t slot = first; slot <= last && queued < 64; ++slot) queued += PrefetchQueueSlot(*range, slot) ? 1 : 0;
    return queued;
}

// (EglantinePS5, e34aca7) True when `host` lies in the guest's memory. A system call handed such a
// pointer gets EFAULT where a slot is Idle, packed or a unit is away (the kernel does not run the
// fault handler), so file I/O copies through a buffer of its own there (common/fs/file.h).
extern "C" int eden_guest_memory_contains(const void* host) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr) return 0;
    const auto at = reinterpret_cast<std::uintptr_t>(host);
    return at >= range->begin.load(std::memory_order_relaxed) && at < range->end;
}

// (EglantinePS5) Whether a read of [host, host + bytes) finds its memory where it is: 0 when it would fault to wake an Idle
// slot, or to bring back a packed one, a unit or one from the swap store. No lock: the slot can change right after,
// and the read is then what any other is. For who looks at the guest's memory now and then and can do without
// (headless/achievements): what sleeps was not written since it was awake.
extern "C" int eden_guest_memory_awake(const void* host, std::size_t bytes) noexcept {
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    if (range == nullptr || bytes == 0) return 1;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed), end = range->end;
    const auto at = reinterpret_cast<std::uintptr_t>(host);
    if (at < begin || at >= end || bytes > end - at) return 1;
    for (std::uintptr_t from = at - begin, stop = from + bytes; from < stop;) {
        const std::size_t slot = from / SparseSlot, within = from % SparseSlot;
        const std::size_t part = std::min<std::size_t>(stop - from, SparseSlot - within);
        const std::uint8_t state = SlotState(*range, slot);
        if (state == SlotIdle) return 0;
        if (state == SlotPacked) {
#ifdef PS5_NATIVE
            const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
            if (table == nullptr || unit_slots == nullptr || !table[slot].units) return 0;
            const std::uint32_t mapped = unit_slots[slot].here & ~unit_slots[slot].idle;
            if ((PinUnitMask(within, part) & ~mapped) != 0) return 0;
#else
            return 0;
#endif
        } else if (state == SlotHoled && (PinMarked(slot) & PinUnitMask(within, part)) != 0) {
            return 0;
        }
        from += part;
    }
    return 1;
}

extern "C" unsigned eden_guest_memory_wanted(void) noexcept {
    return memory_waiters.load(std::memory_order_acquire);
}

// Last resort for a host heap piece, after the direct pool refused even 2 MiB.
// Transfer ownership under the reserve lock: never release then race the keeper
// to reacquire the same memory. The host's committed-block table owns/frees it.
// Leave at least half the configured reserve for guest write faults, and give
// waiting guest writers priority. This does not change the guest's own fallback.
bool TakeHostReserveBlock(std::int64_t* physical) noexcept {
#ifdef PS5_NATIVE
    const char* enabled = std::getenv("EDEN_HOST_RESERVE_TRANSFER");
    if (!physical || !enabled || std::strcmp(enabled, "1") != 0) return false;
    Spin(reserve_lock);
    const auto count = reserve_count.load(std::memory_order_relaxed);
    const bool allowed = service_range.load(std::memory_order_acquire) != nullptr &&
        memory_waiters.load(std::memory_order_acquire) == 0 && count > ReserveTarget() / 2;
    if (allowed) {
        *physical = reserve[count - 1];
        reserve_count.store(count - 1, std::memory_order_relaxed);
    }
    reserve_lock.clear(std::memory_order_release);
    if (allowed) counters.host_reserve_used.fetch_add(1, std::memory_order_relaxed);
    return allowed;
#else
    (void)physical;
    return false;
#endif
}

// The guest's headroom (the reserve): what it holds and what it is to hold, in bytes; both 0 while
// the service does not run or keeps no reserve (the host). headless/performance.cpp counts what is
// not held yet as taken, as all of it was before.
extern "C" void eden_guest_memory_reserve(std::size_t* held, std::size_t* target) noexcept {
#ifdef PS5_NATIVE
    const bool running = service_range.load(std::memory_order_acquire) != nullptr;
    *held = running ? reserve_count.load(std::memory_order_relaxed) * SparseSlot : 0;
    *target = running ? ReserveTarget() * SparseSlot : 0;
#else
    *held = 0;
    *target = 0;
#endif
}


