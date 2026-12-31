// SPDX-License-Identifier: GPL-3.0-or-later
// scan.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The scanner's small steps (a slot back to zero, Fine, shared) and what packing goes by: pack_mutex, EnvOr, how short the pool is.
// Owns: the threads scanner (cram-scan) and keeper (cram-keep, ReserveKeeper is here), scanner_mutex, pack_mutex and the note of who holds it.
// Lock: pack_mutex guards the packed store, the swap store's places and every packing pass. Order: pack_mutex, then a slot's lock.
// Called by: service.inc starts and stops the threads; pack_mutex is taken by the scanner's passes and by requests for memory (recover.inc).

// ---- The scanner ----
std::thread scanner;
std::mutex scanner_mutex;
std::condition_variable scanner_wake;
bool scanner_stop = false;
[[maybe_unused]] void RecoverDryReport() noexcept; // (EglantinePS5) below: the EDEN_RECOVER_DRY_MS line
#ifdef PS5_NATIVE
// The reserve kept full: every 100 ms, so a burst of writes that used it finds it whole again as
// soon as the caches have given memory back (the scanner only passes every 20 s).
std::thread keeper;

void KeepFree() noexcept; // below: slots nothing touches give their blocks up while the pool is nearly empty
void WriteEmergencyRound() noexcept; // below: a guest write waits for a block (WaitForBlock)
void SwapInReport() noexcept; // (EglantinePS5) below: the EDEN_SWAP_IN line, every 10 s
void AheadReport() noexcept;  // (EglantinePS5) below: the EDEN_CRAM_AHEAD line
void PrefetchStart() noexcept; // (EglantinePS5) below: the prefetch threads
void PrefetchStop() noexcept;
void AheadStart() noexcept; // (EglantinePS5) below: the unpack-ahead threads
void AheadStop() noexcept;
void ReserveKeeper() {
    if (eden_cpu_seconds_label) eden_cpu_seconds_label("cram-keep");  // (EglantinePS5: headless/cpu_seconds.cpp)
    std::unique_lock lock{scanner_mutex};
    unsigned emergency_round = 0;
    for (unsigned tick = 1; !scanner_stop; ++tick) {
        // (EglantinePS5) While a guest write waits for a block, and a little after: every 10 ms, the emergency's
        // round first, and the usual work at its usual pace.
        const bool emergency = WriteEmergencyOn() && WriteEmergencyNow();
        scanner_wake.wait_for(lock, std::chrono::milliseconds(emergency ? 10 : 100), [] { return scanner_stop; });
        if (scanner_stop) break;
        lock.unlock();
        if (emergency) {
            WriteEmergencyRound();
            if (++emergency_round % 10 != 0) {
                --tick;
                lock.lock();
                continue;
            }
        } else if (write_emergency_until.load(std::memory_order_relaxed) != 0 && !WriteEmergencyNow()) {
            write_emergency_until.store(0, std::memory_order_relaxed); // (over: no clock read for eden_pool_pressure)
        }
        // (EglantinePS5) The buffers the driver freed and still holds (tools/patch-radv-retire.py: until the GPU ran
        // what was submitted before, and RADV_PS5_RETIRE_HOLD_MS) go back to the pool once their time is up: without
        // this they wait for the driver's next freed buffer or refused allocation. Before the reserve is filled.
        if (&eden_radv_private_radv_ps5_eden_retired_release != nullptr) (void)eden_radv_private_radv_ps5_eden_retired_release();
        RecoverDryReport();
        BorrowExpire(); // (EglantinePS5, EDEN_CRAM_BORROW_MIB)
        FillReserve();
        ClearPendingFreed();
        if (tick % 2 == 0) KeepFree();
        SwapInReport();
        AheadReport();
        lock.lock();
    }
}
#endif

std::uint64_t Mix(std::uint64_t hash, std::uint64_t word) noexcept {
    hash ^= word + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
    return hash * 0xff51afd7ed558ccdull;
}
std::uint64_t SampleHash(std::uintptr_t at) noexcept {
    const auto* word = reinterpret_cast<const volatile std::uint64_t*>(at);
    std::uint64_t hash = 0;
    for (std::size_t i = 0; i < SparseSlot / 8; i += SparseSlot / 8 / 64) hash = Mix(hash, word[i] ^ word[i + 1]);
    return hash;
}
std::uint64_t FullHash(std::uintptr_t at, std::size_t bytes) noexcept {
    const auto* word = reinterpret_cast<const volatile std::uint64_t*>(at);
    std::uint64_t hash = 0;
    for (std::size_t i = 0; i < bytes / 8; ++i) hash = Mix(hash, word[i]);
    return hash;
}

void Fence(std::uintptr_t at) noexcept {
    // A window alias would write past the fence.
    if (SparseRange* range = guest_range.load(std::memory_order_acquire); range && range->aliases &&
        at >= range->begin.load(std::memory_order_relaxed) && at < range->end)
        DropSlotAliases(*range, (at - range->begin.load(std::memory_order_relaxed)) / SparseSlot);
    if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_READ) != 0) std::abort();
}
void Unfence(std::uintptr_t at) noexcept {
    if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_READ | PROT_WRITE) != 0) std::abort();
}

// An Own slot that holds only zeroes goes back. Fenced while it is looked at again.
bool ScanZero(SparseRange& range, std::size_t slot) noexcept {
    LockSlot(range, slot);
    if (SlotState(range, slot) != SlotOwn || SlotPinned(slot)) { // (a pinned slot: the GPU writes past the fence)
        UnlockSlot(range, slot, SlotState(range, slot));
        return false;
    }
    const std::uintptr_t at = SlotAddress(range, slot);
    Fence(at);
    const bool zero = AllZero(at);
    if (zero) ReturnSlot(range, slot);
    else Unfence(at);
    UnlockSlot(range, slot, zero ? SlotZero : SlotOwn);
    return zero;
}

// An Own slot with many pages of zeroes becomes Fine. A racy count first, then the count again fenced.
bool ScanFine(SparseRange& range, std::size_t slot) noexcept {
    const std::uintptr_t at = SlotAddress(range, slot);
    if (counters.passes.load(std::memory_order_relaxed) < range.fine_after[slot]) return false;
    std::size_t zeros = 0;
    for (std::size_t page = 0; page < FinePages; ++page) zeros += PageZero(at + page * FinePage);
    if (zeros < FineMinZeroPages) return false;
    LockSlot(range, slot);
    if (SlotState(range, slot) != SlotOwn || SlotPinned(slot)) {
        UnlockSlot(range, slot, SlotState(range, slot));
        return false;
    }
    Fence(at);
    bool zero[FinePages];
    zeros = 0;
    for (std::size_t page = 0; page < FinePages; ++page) zeros += zero[page] = PageZero(at + page * FinePage);
    bool fined = false;
    if (zeros == FinePages) {
        ReturnSlot(range, slot);
        UnlockSlot(range, slot, SlotZero);
        counters.returns_scan.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (zeros >= FineMinZeroPages) {
        fined = MakeFine(range, slot, zero, FinePages - zeros);
        if (!fined) counters.fine_failures.fetch_add(1, std::memory_order_relaxed);
    }
    if (!fined) Unfence(at);
    UnlockSlot(range, slot, fined ? SlotFine : SlotOwn);
    return fined;
}

// Two slots of the same bytes show one block (the console; the host only counts them).
bool ScanShare(SparseRange& range, std::size_t keep, std::size_t other) noexcept {
    const std::size_t first = std::min(keep, other), second = std::max(keep, other);
    LockSlot(range, first);
    LockSlot(range, second);
    const std::uint8_t keep_state = SlotState(range, keep), other_state = SlotState(range, other);
    bool shared = false;
    if ((keep_state == SlotOwn || keep_state == SlotShared) && other_state == SlotOwn && !SlotPinned(keep) && !SlotPinned(other)) {
        const std::uintptr_t keep_at = SlotAddress(range, keep), other_at = SlotAddress(range, other);
        if (keep_state == SlotOwn) Fence(keep_at);
        Fence(other_at);
        const bool same = std::memcmp(reinterpret_cast<const void*>(keep_at), reinterpret_cast<const void*>(other_at),
                                      SparseSlot) == 0;
#ifdef PS5_NATIVE
        // A block becoming shared counts both slots (the first ShareBlock makes it 1, the second 2); one
        // already shared counts one more. A table that is full shares nothing.
        bool counted = false;
        if (same && ShareBlock(range.physical[keep])) {
            counted = keep_state == SlotShared || ShareBlock(range.physical[keep]);
            if (!counted) (void)UnshareBlock(range.physical[keep]);
        }
        if (counted) {
            if (!MapSlot(other_at, PROT_READ, range.physical[keep])) std::abort();
            if (sceKernelReleaseDirectMemory(range.physical[other], SparseSlot) != 0) std::abort();
            range.physical[other] = range.physical[keep];
            guest_committed.fetch_sub(SparseSlot, std::memory_order_relaxed);
            shared = true;
        }
#else
        (void)same;
#endif
        if (!shared) {
            if (keep_state == SlotOwn) Unfence(keep_at);
            Unfence(other_at);
        }
        if (same) counters.dedup.fetch_add(1, std::memory_order_relaxed);
    }
    UnlockSlot(range, second, second == keep ? (shared ? SlotShared : keep_state) : (shared ? SlotShared : other_state));
    UnlockSlot(range, first, first == keep ? (shared ? SlotShared : keep_state) : (shared ? SlotShared : other_state));
    return shared;
}

// ---- Packing (see "Packed slots" above) ----
// EDEN_CRAM_PACK=0 turns it off. While the pool's largest free block is under PackBelowLargest,
// each scan pass packs up to PackPerPass slots unwritten for ColdSeconds or more, the
// coldest first. A slot packed before waits twice as many passes each time (it came back), and
// one that does not compress to PackMaxRatio is left as it is.
// On unless EDEN_CRAM_PACK=0 (2026-11-09). It only starts once the pool's largest free block is
// below EDEN_CRAM_PACK_BELOW_MIB, so a game that fits never packs. Without PS5 Pro memory (12,224
// MiB) a racing game ran out at every race load without it; with it (GPU-reachable slots
// included, below) it ran a whole race and into the next (the author's measurements). It was off from
// 2026-11-08: sessions that packed showed impossible draws and GPU hangs, but those draws turned out
// to come without packing too (the race-load event), and the hangs with GPU threads waiting for
// memory went with the unpack reserve (EDEN_CRAM_UNPACK_KEEP_MIB).
bool PackEnabled() noexcept {
    static const bool lz4 = &LZ4_compress_default != nullptr && &LZ4_decompress_safe != nullptr &&
                            &LZ4_compressBound != nullptr;
    // (EglantinePS5) Read each time, like ReserveTarget: a game's own default is set when it launches
    // (headless/main.cpp), after the service has started for the first guest range.
    const char* value = std::getenv("EDEN_CRAM_PACK");
    return lz4 && (value == nullptr || value[0] != '0');
}
constexpr std::size_t PackPerPass = 256;                       // 512 MiB of slots
// EDEN_CRAM_PACK_BELOW_MIB / EDEN_CRAM_PACK_COLD_S: when packing starts (largest free block) and how long
// a slot must stay unwritten (tuning; defaults 3072 MiB and 30 s: a racing game without Pro memory needs packing
// to start well before the race load, which takes ~1.5 GB at once).
std::size_t EnvOr(const char* name, std::size_t fallback) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr && *value ? static_cast<std::size_t>(std::strtoull(value, nullptr, 10)) : fallback;
}
std::size_t PackBelowLargest() noexcept {
    return EnvOr("EDEN_CRAM_PACK_BELOW_MIB", 3072) << 20; // (EglantinePS5: read each time, as ReserveTarget)
}
constexpr double PackMaxRatio = 0.6;
std::vector<std::uint8_t> pack_times; // per slot, the scanner's: how often it was packed
std::atomic<bool> pack_refused{false};
std::mutex pack_mutex; // the scanner's cold pass and packing, and eden_memory_recover
thread_local bool holding_pack = false; // this thread holds pack_mutex (a heap growth inside must not wait for it)
std::vector<std::size_t> recover_order; // eden_memory_recover's list, room made once (no allocation there)
std::vector<std::size_t> pack_ready;    // PackPass's, likewise
std::vector<char> pack_scratch;
// (EglantinePS5) The scanner's pass gives pack_mutex up between slots while a request for memory
// waits for it (EDEN_CRAM_PACK_YIELD, default 1; 0: the pass holds it to its end, as before). A
// pass holds it while it hashes every slot it owns, probes up to IdlePerPass of them and packs up to
// PackPerPass (512 MiB): 250 ms a pass on average in a cold 4P racing game race (scan_ms 9349
// for 38 passes), and the driver's allocations on the replay thread waited behind it (frames of
// 466 and 536 ms, "recover 425.6 ms (3, max 182.4)", bench-t-4p at 165-167 s). A request counts
// itself in pack_waiters until it holds the lock; the pass lets it go at its next slot, waits for
// the request to have it and takes it back after it. The keeper (KeepFree) stops at its next slot
// too, and does not start while one waits.
std::atomic<int> pack_waiters{0};
// What the holder of pack_mutex is at, for the freeze note and the watchdog (eden_memory_waits): since when, for how many bytes, as whom, which thread.
std::atomic<std::uint64_t> pack_held_since{0}, pack_held_bytes{0};
std::atomic<const char*> pack_held_by{nullptr};
std::atomic<unsigned long long> pack_held_thread{0};
void PackHeldBy(const char* who) noexcept {
    pack_held_by.store(who, std::memory_order_relaxed);
    pack_held_bytes.store(0, std::memory_order_relaxed);
    pack_held_thread.store((unsigned long long)pthread_self(), std::memory_order_relaxed);
    pack_held_since.store(SwapNow(), std::memory_order_release);
}
std::atomic<std::uint64_t> pack_yields{0}, pack_yield_ns{0};
// eden_memory_recover's requests answered first from the driver's trim and the idle blocks (RecoverFast):
// calls, bytes of idle blocks given, calls that needed nothing more
std::atomic<std::uint64_t> recover_fast_calls{0}, recover_fast_bytes{0}, recover_fast_whole{0};
bool PackYieldOn() noexcept {
    static const bool on = EnvOr("EDEN_CRAM_PACK_YIELD", 1) != 0;
    return on;
}
// (pack_mutex held by this thread, no slot's lock: between two slots of a pass)
void PackYield() noexcept {
    if (pack_waiters.load(std::memory_order_acquire) == 0 || !PackYieldOn()) return;
    const std::uint64_t t0 = SwapNow();
    holding_pack = false;
    pack_held_since.store(0, std::memory_order_relaxed);
    pack_mutex.unlock();
    // The waiters take it in turn; each counts itself out once it holds it (50 ms at most here: a
    // waiter that has not taken it by then finds the lock free at its next try).
    for (int i = 0; i < 500 && pack_waiters.load(std::memory_order_acquire) != 0; ++i) {
        const timespec pause{0, 100'000};
        nanosleep(&pause, nullptr);
    }
    pack_mutex.lock();
    holding_pack = true;
    PackHeldBy("the scanner's pass");
    pack_yields.fetch_add(1, std::memory_order_relaxed);
    pack_yield_ns.fetch_add(SwapNow() - t0, std::memory_order_relaxed);
}

#ifdef PS5_NATIVE
extern "C" [[gnu::weak]] std::int32_t sceKernelAvailableDirectMemorySize(std::int64_t, std::int64_t, std::size_t, std::int64_t*, std::size_t*);
#endif
// Do the switches above work now? Set in the environment: from the start. By default: once the pool had less than EDEN_CRAM_PIN_BELOW_MIB
// (2048) free in 2 MiB pieces in this game, and from then on; a game that always has more stays as it was.
std::atomic<bool> waste_on{false};
bool WasteOn() noexcept { return waste_on.load(std::memory_order_relaxed); }
void WasteLook() noexcept;
bool PoolShortForPacking() noexcept {
#ifdef PS5_NATIVE
    const auto total = sceKernelGetDirectMemorySize();
    std::int64_t start = 0;
    std::size_t largest = 0;
    return total > 0 && &sceKernelAvailableDirectMemorySize != nullptr &&
           sceKernelAvailableDirectMemorySize(0, total, SparseSlot, &start, &largest) == 0 &&
           largest < PackBelowLargest();
#else
    return false;
#endif
}

// What the pool has free in aligned 2 MiB pieces (what a guest slot, the driver and the heap take).
// 0 when it cannot be read.
#ifdef PS5_NATIVE
struct PoolRegion { std::int64_t start; std::int64_t end; std::int32_t type; };
extern "C" [[gnu::weak]] std::int32_t sceKernelDirectMemoryQuery(std::int64_t, int, PoolRegion*, std::size_t);
#endif
std::size_t PoolFreePieces() noexcept {
#ifdef PS5_NATIVE
    const std::int64_t total = sceKernelGetDirectMemorySize();
    if (total <= 0 || &sceKernelDirectMemoryQuery == nullptr) return 0;
    const auto pieces = [](std::int64_t from, std::int64_t to) noexcept {
        const std::int64_t first = (from + std::int64_t(SparseSlot) - 1) / std::int64_t(SparseSlot);
        const std::int64_t last = to / std::int64_t(SparseSlot);
        return last > first ? static_cast<std::size_t>(last - first) * SparseSlot : std::size_t{0};
    };
    std::size_t free_bytes = 0;
    std::int64_t offset = 0;
    unsigned regions = 0;
    PoolRegion region{};
    while (offset < total && regions < 16384 && sceKernelDirectMemoryQuery(offset, 1, &region, sizeof(region)) == 0 &&
           region.end > offset) {
        free_bytes += pieces(offset, region.start);
        offset = region.end;
        ++regions;
    }
    if (regions < 16384) free_bytes += pieces(offset, total);
    return free_bytes;
#else
    return 0;
#endif
}
// Idle slots (above): how long a slot must stay untouched before it is packed, how long a touched
// slot is left alone (doubled each time it was touched, up to 8 times: ProbeSlot), and how many
// slots a pass may make Idle (2 GiB).
std::size_t IdleSeconds() noexcept {
    static const std::size_t seconds = EnvOr("EDEN_CRAM_IDLE_S", 10);
    return seconds;
}
std::size_t IdleBackoff() noexcept {
    static const std::size_t seconds = EnvOr("EDEN_CRAM_IDLE_BACKOFF_S", 5);
    return seconds;
}
constexpr std::size_t IdlePerPass = 1024;

// (ColdPass, below: a sampled hash of each Own slot, and when it last changed.)
std::vector<std::uint64_t> cold_hash;
std::vector<std::uint32_t> cold_since; // per Own slot: when its hash last changed (s, steady clock)

// Slots that did not compress when last looked at, until they are written again (ColdPass sees their
// sampled hash change): LZ4 is not tried on them again.
std::uint8_t* pack_raw = nullptr;
// Slots the swap store did not hold all of when they were last to go there without a write, until
// they are written again: not hashed and looked up again for nothing.
std::uint8_t* swap_absent = nullptr;
// A recovery is packing (pack_mutex held): a packed slot's block goes straight back to the pool, not
// to the blocks kept for unpacking, and pack_released tells whether it did (the store may have taken
// it instead). The driver asked 32 MiB back, was told 32 MiB, and found none: the blocks had gone to
// refill what unpacks had used, and its allocation ended the session.
bool recovering = false, pack_released = false;
std::atomic<std::uint64_t> swap_last_resort{0}; // slots that went to the swap store as a request's last resort (RecoverMemory)
// May the slot go to the swap store: never; only if that writes nothing (the store holds all of it);
// with writes, inside the budget's part that is not kept for failed allocations; with writes down
// to the budget's last byte.
enum class Swap { No, Reuse, Yes, Urgent };

