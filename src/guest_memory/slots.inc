// SPDX-License-Identifier: GPL-3.0-or-later
// slots.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Slots: their states, their lock (bit 7 of the state), the counters, and what the 64-bit fastmem window shows of a slot (its aliases).
// Owns: service_range, the range the service runs for, and its switches (*_requested); the alias entries; the clears put off (DeferFreedClears).
// Lock: a slot's own (LockSlot .. UnlockSlot). Its aliases are changed with the slot locked only.
// Called by: every other part; a fault handler too, so nothing here allocates or takes a mutex.

namespace {
enum : std::uint8_t { SlotZero = 0, SlotOwn = 1, SlotShared = 2, SlotFine = 3, SlotPacked = 4, SlotIdle = 5, SlotClean = 6, SlotHoled = 7, SlotLock = 0x80, SlotMask = 0x7f };
// (EglantinePS5) SlotHoled: Own and pinned by a GPU view, with units marked by EDEN_CRAM_PIN_CHECK that the CPU cannot reach ("Pinned units"
// below). LockSlot hands such a slot over whole, as Own: only LockSlotRaw's callers see the state.
constexpr std::size_t FinePage = 16384, FinePages = SparseSlot / FinePage;
// A written slot becomes Fine with at least this many pages of zeroes (512 KiB given back).
constexpr std::size_t FineMinZeroPages = 32;
// A slot made whole again by a write waits 1, 2, 4 ... 1024 scan passes before it may be Fine again.
constexpr unsigned FineBackoffMax = 10;

// Duplicate sharing is off unless asked for (dev-settings cram_dedup=on): on the console it found a
// dozen 2 MiB pairs that were written apart within a minute, and with it on a large game held 20 FPS
// instead of 30 (the GPU worker waited for every fence, once a frame) where it held 30 without.
std::atomic<bool> service_requested{true}, scan_requested{true}, dedup_requested{false}, fine_requested{true};
std::atomic<SparseRange*> service_range{nullptr}; // the guest range the service runs for
std::atomic<SparseRange*> probe_range{nullptr};   // the self-test's range
std::atomic<int> service_state{0};                // 0 not tested, 1 works here, 2 does not
const char* service_refused = "";

struct Counters {
    std::atomic<std::uint64_t> faults{0}, promotions{0}, copies{0}, waits{0};
    std::atomic<std::uint64_t> returns_clear{0}, returns_free{0}, returns_scan{0}, dedup{0};
    std::atomic<std::uint64_t> reserve_used{0}, host_reserve_used{0}, failures{0}, passes{0}, scan_ns{0};
    std::atomic<std::uint64_t> fined{0}, unfined{0}, fine_failures{0};
    std::atomic<std::uint64_t> gpu_zero_skipped{0}; // bytes of GPU zeroes not written (WriteGuestMemory)
};
Counters counters;
// (EglantinePS5) A write to a Fine slot makes it whole on the writing thread, inside its fault: a block of 2 MiB taken,
// the slot copied into it and mapped (PromoteFine). Of the ~1700 slots a cold 2P run of a racing game makes Fine,
// ~1550 are made whole again before its end (EDEN_CRAM fined/unfined), on the game's threads. Measured here: the ns
// in PromoteFine and the promotions by how many times the slot had been made whole before (1st, 2nd, 3rd, later),
// on the EDEN_FASTMEM64 line (unfine=ms/1st/2nd/3rd/later). EDEN_CRAM_FINE_BACKOFF=<n> (default 0: as before; at most
// 8): a slot made whole waits 2^n times longer before it may be Fine again (1, 2, 4 ... scan passes times 2^n), which
// trades the memory its pages of zeroes would give back meanwhile for fewer of these copies.
std::atomic<std::uint64_t> unfine_ns{0}, unfine_times[4];
unsigned FineBackoffExtra() noexcept {
    static const unsigned extra = [] {
        const char* value = std::getenv("EDEN_CRAM_FINE_BACKOFF");
        // Default 4 since pgo-use204 (cold 2P: PromoteFine 356 ms a run against 705, lowest window 96.8 against 95.8, held memory about the same)
        return value != nullptr && value[0] != 0 ? static_cast<unsigned>(std::clamp<long>(std::strtol(value, nullptr, 10), 0, 8)) : 4u;
    }();
    return extra;
}

// ---- The 64-bit fastmem window's aliases (src/host_memory.cpp, Window64; backported from ProsperoEden) ----
// A window region (2 MiB) shows a slot's block from a JIT fault until the slot's block changes. Every
// change of a slot's block or protection (a promotion, a return, a scan's fence) first drops its
// aliases, under the slot's lock: a stale alias would reach memory the slot gave up. An entry is the
// window address, plus AliasReadOnly when it shows the block read-only, or AliasSmall when it shows
// 16 KiB pieces of it rather than the whole block.
// (EglantinePS5) 32, from 4: a slot of thread stacks is shown at one window region per stack, and
// host code that faults there has no other path (Window64::FaultStrict). 64, from 32: a slot's 128
// pieces of 16 KiB may lie in as many regions (a racing game's chunks), and since a guest map or
// unmap no longer drops its whole region (EDEN_FASTMEM64_PIECE_DROP) a slot keeps its entries longer;
// a full table now gives up an entry (TakeAliasEntry, window_alias_entries.h) rather than refusing.
constexpr unsigned AliasesPerSlot = 64;
constexpr std::uintptr_t AliasReadOnly = 1, AliasSmall = 2;
// (EglantinePS5, EDEN_CRAM_PIN_PARTS) And with AliasSmall, how the slot's pieces lie in the region: the slot's piece at the region's first,
// + 128 (1 to 255), or 0 where the region shows pieces of the slot in more than one line. A region shown whole has the slot in line.
constexpr unsigned AliasPlaceShift = 4;
constexpr std::uintptr_t AliasPlaceMask = std::uintptr_t{0xFF} << AliasPlaceShift, AliasFlags = AliasReadOnly | AliasSmall | AliasPlaceMask;
constexpr std::uintptr_t AliasInLine = 128;
constexpr std::uintptr_t AliasPlaceOf(std::uintptr_t alias) noexcept {
    return (alias & AliasSmall) != 0 ? (alias & AliasPlaceMask) >> AliasPlaceShift : AliasInLine;
}
// The entry `was` (0: a new one) of the region at `region_at` once it shows the slot's pieces from byte `offset` on at `at`.
constexpr std::uintptr_t AliasOfPieces(std::uintptr_t was, std::uintptr_t region_at, std::uintptr_t at, std::size_t offset) noexcept {
    constexpr std::size_t Piece = 16384;
    const std::uintptr_t place = offset / Piece + AliasInLine - (at - region_at) / Piece;
    return region_at | AliasSmall | (was == 0 || AliasPlaceOf(was) == place ? place << AliasPlaceShift : 0);
}
static_assert(AliasOfPieces(0, 0x200000, 0x204000, 0) == (0x200000 | AliasSmall | std::uintptr_t{127} << AliasPlaceShift));
static_assert(AliasPlaceOf(AliasOfPieces(0x200000, 0x200000, 0x204000, 0x4000)) == AliasInLine);
static_assert(AliasPlaceOf(AliasOfPieces(0x200000, 0x200000, 0x204000, 0)) == 0);
std::atomic<std::uint64_t> aliases_made{0}, aliases_dropped{0}, aliases_refused{0};
// (EglantinePS5) Entries given up by a full table, their regions voided whole (shown again by faults).
std::atomic<std::uint64_t> aliases_evicted{0};
std::atomic<unsigned> alias_evict_turn{0};
// The window asked for a slot or a page at least once (EDEN_FASTMEM64=1): a slot in 64 KiB units
// then comes back whole at a touch, as the window can only show whole blocks ("Units" below).
std::atomic<bool> window_seen{false};
// The window region at `at` shows nothing again: a reservation straight over the mapping.
// (EglantinePS5) Or `bytes` of it from `at` (16 KiB pieces: Window64's piece drops), counted by kind
// (fastmem.h, WindowCall).
void VoidWindowRegion([[maybe_unused]] std::uintptr_t at, std::size_t bytes = SparseSlot) noexcept {
    const bool whole = bytes == SparseSlot;
    Eden::Fastmem::WindowCall call{whole ? Eden::Fastmem::CallVoid : Eden::Fastmem::CallVoidPieces};
#ifdef PS5_NATIVE
    const std::size_t alignment = whole ? SparseSlot : FinePage;
    void* address = reinterpret_cast<void*>(at);
    if (sceKernelReserveVirtualRange(&address, bytes, MAP_FIXED, alignment) == 0 && address == reinterpret_cast<void*>(at))
        return;
    Eden::Fastmem::WindowCall unmap{Eden::Fastmem::CallVoidUnmap};
    address = reinterpret_cast<void*>(at);
    if (munmap(address, bytes) != 0 || sceKernelReserveVirtualRange(&address, bytes, MAP_FIXED, alignment) != 0 ||
        address != reinterpret_cast<void*>(at))
        std::abort(); // a window region left mapped would expose memory the slot gives up
#else
    if (mmap(reinterpret_cast<void*>(at), bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) ==
        MAP_FAILED)
        std::abort();
#endif
}
// The slot's entry for the window region `window_at` (`*known`), a free one, or one given up by another
// region, which is voided whole first (TakeAliasEntry). Slot locked.
std::uintptr_t* SlotAliasEntry(SparseRange& range, std::size_t slot, std::uintptr_t window_at, bool* known) noexcept {
    bool evicted = false;
    std::uintptr_t* const entry = Eden::Fastmem::TakeAliasEntry(
        &range.aliases[slot * AliasesPerSlot], AliasesPerSlot, window_at, AliasFlags,
        alias_evict_turn.fetch_add(1, std::memory_order_relaxed), known, &evicted,
        [](std::uintptr_t region) noexcept { VoidWindowRegion(region); });
    if (evicted) {
        aliases_evicted.fetch_add(1, std::memory_order_relaxed);
        aliases_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    return entry;
}
// Slot locked.
void DropSlotAliases(SparseRange& range, std::size_t slot) noexcept {
    if (!range.guest || !range.aliases) return;
    for (unsigned i = 0; i < AliasesPerSlot; ++i)
        if (auto& alias = range.aliases[slot * AliasesPerSlot + i]) {
            VoidWindowRegion(alias & ~AliasFlags);
            alias = 0;
            aliases_dropped.fetch_add(1, std::memory_order_relaxed);
        }
}
// (EglantinePS5) EDEN_CRAM_PIN_PARTS (default 1; 0 = as before): a pinned slot in units gives units up (PinFree) or gets one back (UnitBack) with
// the slot's other units left as they are. Each time the slot went whole from the window and from its own addresses, up to 32 mappings were
// made anew, and what the game used of its other units faulted again. The units are also packed before the slot is locked (the
// bytes compared after): a fault there waited for zstd, with the window's lock held, so every other core's faults waited too; and a slot of
// which nothing packs is not touched at all. An adventure game (run 413c): each look, every 30 s, was a second or two of 230 to 930 ms of faults.
bool PinParts() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_PIN_PARTS");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
std::atomic<std::uint64_t> parts_voided{0}; // parts of window regions voided so
// What the window shows of the 64 KiB units in `mask` goes, the slot's others stay. For a slot in units of which some have no memory and some
// do: then no mapping covers 2 MiB (one that does may be a large page, which is not split). The slot is locked.
[[maybe_unused]] void DropSlotUnits(SparseRange& range, std::size_t slot, std::uint32_t mask) noexcept {
    if (!range.guest || !range.aliases) return;
    constexpr long Piece = 16384, Pieces = 128, PerUnit = 4;
    for (unsigned i = 0; i < AliasesPerSlot; ++i) {
        auto& alias = range.aliases[slot * AliasesPerSlot + i];
        if (!alias) continue;
        const std::uintptr_t region = alias & ~AliasFlags;
        const std::uintptr_t place = AliasPlaceOf(alias);
        if (place == 0) {
            VoidWindowRegion(region);
            alias = 0;
            aliases_dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const long first = static_cast<long>(place) - static_cast<long>(AliasInLine); // (the slot's piece at the region's first)
        for (long unit = 0; unit < 32;) {
            if (!(mask >> unit & 1)) {
                ++unit;
                continue;
            }
            long end = unit + 1;
            while (end < 32 && (mask >> end & 1)) ++end;
            const long lo = std::max(0L, unit * PerUnit - first), hi = std::min(Pieces, end * PerUnit - first);
            if (lo < hi) {
                VoidWindowRegion(region + static_cast<std::uintptr_t>(lo * Piece), static_cast<std::size_t>((hi - lo) * Piece));
                parts_voided.fetch_add(1, std::memory_order_relaxed);
            }
            unit = end;
        }
    }
}
void ResetCounters() noexcept {
    for (auto* counter : {&counters.faults, &counters.promotions, &counters.copies, &counters.waits,
                          &counters.returns_clear, &counters.returns_free, &counters.returns_scan, &counters.dedup,
                          &counters.reserve_used, &counters.host_reserve_used, &counters.failures, &counters.passes, &counters.scan_ns,
                          &counters.fined, &counters.unfined, &counters.fine_failures, &counters.gpu_zero_skipped})
        counter->store(0, std::memory_order_relaxed);
}

// Freed pages cleared (GuestMemoryFreedPart, below).
std::atomic<std::uint64_t> freed_part_calls{0}, freed_part_bytes{0};
// Idle blocks RecoverMemory gave back (GiveBackIdleBlocks).
std::atomic<std::uint64_t> idle_given_back{0}, idle_give_back_calls{0};
// What the keeper had given back before an allocation failed (KeepFree).
std::atomic<std::uint64_t> keeper_calls{0}, keeper_bytes{0};

void PinMakeWhole(SparseRange& range, std::size_t slot) noexcept; // "Pinned units" below
// (EglantinePS5) A wait for another thread's spin lock or slot, on a thread of any priority: a short while with sched_yield, then in sleeps. On the console
// sched_yield lets no thread of a lower priority in, and a holder without a CPU would never let go (src/direct_memory.c, "This file's two locks").
inline void WaitTurn(unsigned& turns) noexcept {
    if (++turns < 256) {
        sched_yield();
        return;
    }
    const timespec nap{0, 50'000};
    nanosleep(&nap, nullptr);
}
bool LockSlotRaw(SparseRange& range, std::size_t slot, bool count_wait = false) noexcept {
    auto& state = range.state[slot];
    bool waited = false;
    unsigned turns = 0;
    for (;;) {
        std::uint8_t value = state.load(std::memory_order_relaxed);
        if (!(value & SlotLock) &&
            state.compare_exchange_weak(value, value | SlotLock, std::memory_order_acquire, std::memory_order_relaxed))
            break;
        waited = true;
        WaitTurn(turns);
    }
    if (waited && count_wait) counters.waits.fetch_add(1, std::memory_order_relaxed);
    return waited;
}
bool LockSlot(SparseRange& range, std::size_t slot, bool count_wait = false) noexcept {
    const bool waited = LockSlotRaw(range, slot, count_wait);
    if (range.state[slot].load(std::memory_order_relaxed) == (SlotHoled | SlotLock)) PinMakeWhole(range, slot);
    return waited;
}
// (EglantinePS5) LockSlot for a fault handler (counted as a wait, as LockSlot's count_wait): how long it waited, and what the
// holder was doing with the swap store meanwhile (slot_io: 1 sending the slot there, 2 reading it back; a hint).
std::uint8_t SlotIoOf(std::size_t slot) noexcept;
std::uint64_t SwapNow() noexcept;
bool LockSlotTimed(SparseRange& range, std::size_t slot, std::uint64_t* wait_ns, std::uint8_t* holder, bool count = true) noexcept {
    auto& state = range.state[slot];
    std::uint64_t start = 0;
    unsigned turns = 0;
    for (;;) {
        std::uint8_t value = state.load(std::memory_order_relaxed);
        if (!(value & SlotLock) &&
            state.compare_exchange_weak(value, value | SlotLock, std::memory_order_acquire, std::memory_order_relaxed))
            break;
        if (start == 0) start = SwapNow();
        if (*holder == 0) *holder = SlotIoOf(slot);
        WaitTurn(turns);
    }
    if (start == 0) return false;
    if (count) counters.waits.fetch_add(1, std::memory_order_relaxed);
    *wait_ns = SwapNow() - start;
    return true;
}
// The lock, if the slot is not locked now. For whoever holds pack_mutex: a fault handler keeps its
// slot locked while it waits for a block, and asks for pack_mutex meanwhile to have memory given
// back (WaitForBlock). Waiting for that slot here would hold both up until the handler gave up,
// 50 s later, with its access refused. A locked slot is in use: it is left for another time.
bool TryLockSlotRaw(SparseRange& range, std::size_t slot) noexcept {
    auto& state = range.state[slot];
    std::uint8_t value = state.load(std::memory_order_relaxed);
    return !(value & SlotLock) &&
           state.compare_exchange_strong(value, value | SlotLock, std::memory_order_acquire, std::memory_order_relaxed);
}
bool TryLockSlot(SparseRange& range, std::size_t slot) noexcept {
    if (!TryLockSlotRaw(range, slot)) return false;
    if (range.state[slot].load(std::memory_order_relaxed) == (SlotHoled | SlotLock)) PinMakeWhole(range, slot);
    return true;
}
std::size_t FineKept(SparseRange& range, std::size_t slot) noexcept {
    return range.fine[slot] & 0xff;
}
std::uint8_t SlotState(SparseRange& range, std::size_t slot) noexcept {
    return range.state[slot].load(std::memory_order_acquire) & SlotMask;
}
// Sets the state and lets the slot go.
void UnlockSlot(SparseRange& range, std::size_t slot, std::uint8_t to) noexcept {
    // Packed: no block. Idle and Clean: a block that may not be written yet (CommitSparsePage must
    // come through ServiceCommit).
    range.owned[slot].store(to != SlotZero && to != SlotPacked && to != SlotIdle && to != SlotClean, std::memory_order_release);
    range.state[slot].store(to, std::memory_order_release);
}
std::uintptr_t SlotAddress(SparseRange& range, std::size_t slot) noexcept {
    return range.begin.load(std::memory_order_relaxed) + slot * SparseSlot;
}

// (EglantinePS5) EDEN_GUEST_FREE_DEFER: see GuestMemoryFreedPart.
[[maybe_unused]] bool DeferFreedClears() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_GUEST_FREE_DEFER");
        return value != nullptr && value[0] == '1';   // default 0 since 2026-12-09: small gain (~0.3 s core per run), new concurrency; A/B first
    }();
    return on;
}
std::atomic<std::atomic<std::uint64_t>*> pending_clear{nullptr};   // a bit per 4 KiB page of the guest's memory
std::size_t pending_clear_words = 0;   // (written before pending_clear is published)
std::atomic<bool> pending_clear_any{false};
std::atomic<std::uint64_t> pending_marked_bytes{0}, pending_cleared_bytes{0}, pending_handed_bytes{0};
std::once_flag pending_clear_once;
constexpr std::size_t PendingPage = 4096;
[[maybe_unused]] std::atomic<std::uint64_t>* PendingClear(SparseRange& range) noexcept {
    std::call_once(pending_clear_once, [&range] {
        const std::size_t pages = (range.end - range.begin.load(std::memory_order_relaxed)) / PendingPage;
        const std::size_t words = (pages + 63) / 64;
        auto* table = new (std::nothrow) std::atomic<std::uint64_t>[words]();
        if (table == nullptr) return;
        pending_clear_words = words;
        pending_clear.store(table, std::memory_order_release);
    });
    return pending_clear.load(std::memory_order_acquire);
}
// Marks the whole 4 KiB pages of [offset, offset + bytes); false when it cannot (the caller clears them itself).
[[maybe_unused]] bool MarkPendingClear(SparseRange& range, std::uint64_t offset, std::size_t bytes) noexcept {
    if (!DeferFreedClears() || offset % PendingPage || bytes % PendingPage) return false;
    auto* const table = PendingClear(range);
    if (table == nullptr || (offset + bytes) / PendingPage > pending_clear_words * 64) return false;
    for (std::uint64_t page = offset / PendingPage, end = (offset + bytes) / PendingPage; page < end;) {
        const std::uint64_t word = page / 64, first = page % 64;
        const std::uint64_t count = std::min<std::uint64_t>(64 - first, end - page);
        const std::uint64_t bits = (count == 64 ? ~0ull : ((1ull << count) - 1)) << first;
        table[word].fetch_or(bits, std::memory_order_release);
        page += count;
    }
    pending_marked_bytes.fetch_add(bytes, std::memory_order_relaxed);
    pending_clear_any.store(true, std::memory_order_release);
    return true;
}
// The marked pages cleared, slot by slot under its lock (the reserve keeper's thread, every 100 ms).
[[maybe_unused]] void ClearPendingFreed() noexcept {
    auto* const table = pending_clear.load(std::memory_order_acquire);
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (table == nullptr || range == nullptr || !pending_clear_any.exchange(false, std::memory_order_acq_rel)) return;
    constexpr std::uint64_t WordsPerSlot = SparseSlot / PendingPage / 64;
    for (std::size_t first = 0; first < pending_clear_words; first += WordsPerSlot) {
        bool any = false;
        for (std::size_t w = first; w < first + WordsPerSlot && w < pending_clear_words && !any; ++w)
            any = table[w].load(std::memory_order_relaxed) != 0;
        if (!any) continue;
        const std::size_t slot = first / WordsPerSlot;
        // (a slot locked now, maybe by a fault waiting for memory, is left for the next round)
        if (!TryLockSlot(*range, slot)) {
            pending_clear_any.store(true, std::memory_order_release);
            continue;
        }
        const std::uint8_t state = SlotState(*range, slot);
        for (std::size_t w = first; w < first + WordsPerSlot && w < pending_clear_words; ++w) {
            const std::uint64_t bits = table[w].load(std::memory_order_acquire);
            if (bits == 0) continue;
            if (state == SlotOwn) {
                for (std::uint64_t left = bits; left != 0; left &= left - 1) {
                    const std::size_t page = w * 64 + static_cast<std::size_t>(__builtin_ctzll(left));
                    std::memset(reinterpret_cast<void*>(SlotAddress(*range, slot) + (page * PendingPage) % SparseSlot), 0,
                                PendingPage);
                }
                const std::uint64_t cleared = static_cast<std::uint64_t>(__builtin_popcountll(bits)) * PendingPage;
                freed_part_bytes.fetch_add(cleared, std::memory_order_relaxed);
                pending_cleared_bytes.fetch_add(cleared, std::memory_order_relaxed);
            }
            table[w].fetch_and(~bits, std::memory_order_acq_rel);   // (only marked pages: none marked meanwhile went, under the lock)
        }
        UnlockSlot(*range, slot, state);
    }
}


