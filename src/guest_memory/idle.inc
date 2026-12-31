// SPDX-License-Identifier: GPL-3.0-or-later
// idle.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Idle and Clean slots (which slots nothing touches), the marks of pinned units, and the blocks kept ready: reserve, unpacking, frame path.
// Owns: when a slot was last touched and rewritten; the kept blocks (ReserveBlock, KeepForUnpack, FrameKeep*); ShareBlock and UnshareBlock.
// Lock: the slot's for its marks and state; a spin lock for each kind of kept block.
// Called by: the fault (fault.inc, handler.inc), the scanner and the keeper.

// ---- Idle slots: which slots nothing touches ----
// Packing used to choose slots by when they were last written (a sampled hash each pass). Reads are
// not seen that way: more than half of the slots packed in a racing game session were read and
// unpacked again (packs=1252 unpacks=724), a block and 2 MiB of LZ4 each time. For the swap store
// that would be a write each time. So while the pool is short the scanner takes all access away
// from slots for a while (Idle: the block stays, mprotect only). A slot the game or the emulator
// touches faults once and has its access back (a signal and an mprotect); it is then left alone
// for IdleBackoff seconds, twice as long each time it was woken or unpacked. A slot still Idle
// after IdleSeconds is one nothing reads or writes: those are packed, the longest idle first, and
// only those go to the swap store. EDEN_CRAM_IDLE=0 goes back to choosing by writes (and no swap).
bool IdleEnabled() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_IDLE");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
std::uint32_t* idle_since = nullptr;                    // per slot: when it was made Idle (s)
// Per slot: how often it was written again after it had stayed unwritten for RecycleQuietSeconds or
// more. That is memory the game reuses (a pool it loads the next track into): untouched for
// minutes, it looks like the best there is to take, and what is written to the store for it is
// thrown away at the game's next write. In a 14-minute racing game session 684 of 979 slots
// written to the store ended that way, whether they had been unwritten for one minute (79%) or for
// five to ten (61%): how long a slot has been unwritten does not tell the two kinds apart, its
// history does. Counted for free by the scanner, which sees a slot's sampled hash change
// (ColdPass), and by the write that drops a slot's copy in the store (MakeDirty, under the slot's
// lock; rewrite_noted keeps the scanner from counting that write again). Slots never counted go
// to the store first. The others go only when a request for memory would otherwise get nothing
// (RecoverMemory): they used to go once they had stayed unwritten for 2, 4, 8, then 16 minutes,
// and of the slots written that way after one and two such counts 74% and 83% were thrown away
// by the game's next write.
constexpr std::uint32_t RecycleQuietSeconds = 30;
std::atomic<std::uint8_t>* swap_rewritten = nullptr;
std::atomic<std::uint8_t>* rewrite_noted = nullptr;
void NoteRewritten(std::size_t slot) noexcept {
    if (swap_rewritten == nullptr) return;
    if (const auto times = swap_rewritten[slot].load(std::memory_order_relaxed); times < 255)
        swap_rewritten[slot].store(static_cast<std::uint8_t>(times + 1), std::memory_order_relaxed);
}
unsigned Rewritten(std::size_t slot) noexcept {
    return swap_rewritten != nullptr ? swap_rewritten[slot].load(std::memory_order_relaxed) : 0;
}
// What a slot was when it went to the swap store with a write (per slot: SwapAgeClass in bits 0-2,
// how often it had been written again in bits 4-5; bit 6 for one that went without a write, all of
// it being there), and how many of each kind were written and then dropped by a write of the game's
// (the report's EDEN_SWAP_AGES line).
std::uint8_t* swap_age_class = nullptr;
std::atomic<std::uint32_t> swap_age_written[6], swap_age_dropped[6], swap_kind_written[4], swap_kind_dropped[4];
unsigned SwapAgeClass(std::uint32_t unwritten_s) noexcept {
    return unwritten_s < 30 ? 0 : unwritten_s < 60 ? 1 : unwritten_s < 120 ? 2 : unwritten_s < 300 ? 3 : unwritten_s < 600 ? 4 : 5;
}
// A slot goes to the swap store (pack_mutex held): what it is then, and whether any of it was written.
void NoteSwapWrite(std::size_t slot, std::uint32_t unwritten_s, bool wrote) noexcept {
    if (swap_age_class == nullptr) return;
    const unsigned age = SwapAgeClass(unwritten_s), kind = std::min<unsigned>(Rewritten(slot), 3);
    swap_age_class[slot] = static_cast<std::uint8_t>(age | kind << 4 | (wrote ? 0 : 0x40));
    if (!wrote) return;
    swap_age_written[age].fetch_add(1, std::memory_order_relaxed);
    swap_kind_written[kind].fetch_add(1, std::memory_order_relaxed);
}
std::atomic<std::uint32_t>* touch_since = nullptr;      // per slot: when it was last woken or unpacked (s)
std::atomic<std::uint8_t>* touch_times = nullptr;       // per slot: how often
std::atomic<std::uint64_t> idled{0}, idle_woken{0};
// Read faults that found their slot Clean already (HandleGuestWriteFault), and those that then
// faulted again at once: the fault's write bit was wrong if these are many.
std::atomic<std::uint64_t> clean_late_reads{0}, clean_refaults{0};
std::uint32_t ColdNow() noexcept;
void NoteTouched(std::size_t slot) noexcept {
    if (touch_since == nullptr) return;
    touch_since[slot].store(ColdNow(), std::memory_order_relaxed);
    if (const auto times = touch_times[slot].load(std::memory_order_relaxed); times < 255)
        touch_times[slot].store(static_cast<std::uint8_t>(times + 1), std::memory_order_relaxed);
}
// Own or Clean -> Idle (the scanner; the slot is locked).
bool MakeIdle(SparseRange& range, std::size_t slot, std::uint32_t now) noexcept {
    DropSlotAliases(range, slot);
    if (mprotect(reinterpret_cast<void*>(SlotAddress(range, slot)), SparseSlot, PROT_NONE) != 0) return false;
    if (idle_since != nullptr) idle_since[slot] = now;
    idled.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// Idle -> Clean (the swap store has its bytes: read-only) or Own (a fault handler; the slot is locked).
std::uint8_t WakeIdle(SparseRange& range, std::size_t slot) noexcept {
    const bool clean = InSwap(slot);
    if (mprotect(reinterpret_cast<void*>(SlotAddress(range, slot)), SparseSlot, clean ? PROT_READ : PROT_READ | PROT_WRITE) != 0)
        std::abort();
    NoteTouched(slot);
    idle_woken.fetch_add(1, std::memory_order_relaxed);
    return clean ? SlotClean : SlotOwn;
}
// Clean or Idle -> Own for a write: read-write, and where the swap store has its bytes (as they
// were) is forgotten. The store keeps them: units the write leaves alone are found there again.
bool MakeDirty(SparseRange& range, std::size_t slot) noexcept {
    DropSlotAliases(range, slot); // read-only aliases of a Clean slot
    if (mprotect(reinterpret_cast<void*>(SlotAddress(range, slot)), SparseSlot, PROT_READ | PROT_WRITE) != 0) std::abort();
    if (InSwap(slot)) {
        ForgetPacked(slot);
        swap_dirtied.fetch_add(1, std::memory_order_relaxed);
        NoteRewritten(slot);
        if (rewrite_noted != nullptr) rewrite_noted[slot].store(1, std::memory_order_relaxed);
        if (const std::uint8_t was = swap_age_class != nullptr ? swap_age_class[slot] : 0x40; !(was & 0x40)) {
            swap_age_dropped[(was & 7) % 6].fetch_add(1, std::memory_order_relaxed);
            swap_kind_dropped[(was >> 4) & 3].fetch_add(1, std::memory_order_relaxed);
        }
    }
    return true;
}

// ---- (EglantinePS5) Pinned units, EDEN_CRAM_PIN_CHECK: the marks (the slot is locked for each of these) ----
constexpr std::uint32_t PinZero = 2; // (another unit's hash is odd)
struct PinCounts {
    std::atomic<std::uint64_t> marked[2]{}, back[2][PinBacks]{}, readers[WaitClasses]{}, soon[2]{}, changed{0}, gpu_bits{0}, verified{0};
    std::atomic<std::uint64_t> sampled{0}, sampled_to{0};
    std::atomic<std::uintptr_t> changed_at{0};
};
PinCounts pin_counts;
std::uint32_t PinHash(const std::uint8_t* bytes) noexcept {
    if (SwapUnitZero(bytes)) return PinZero;
    return static_cast<std::uint32_t>(SwapUnitHash(bytes) >> 32) | 1u;
}
[[maybe_unused]] void PinShown(std::size_t slot, std::size_t within, std::size_t bytes, int by) noexcept {
    PinTable* const table = pin_table.load(std::memory_order_acquire);
    if (table == nullptr) return;
    for (std::uint32_t mask = PinUnitMask(within, bytes); mask != 0; mask &= mask - 1)
        table->units[slot * SwapUnits + static_cast<std::size_t>(__builtin_ctz(mask))].shown.fetch_add(static_cast<std::uint32_t>(by), std::memory_order_relaxed);
}
#ifdef PS5_NATIVE
bool PinMap(std::uintptr_t at, std::size_t bytes, int protection, std::int64_t physical) noexcept {
    void* address = reinterpret_cast<void*>(at);
    return sceKernelMapDirectMemory(&address, bytes, protection, MAP_FIXED, physical, FinePage) == 0 && address == reinterpret_cast<void*>(at);
}
#endif
void PinChanged(std::uintptr_t at) noexcept {
    pin_counts.changed.fetch_add(1, std::memory_order_relaxed);
    pin_counts.changed_at.store(at, std::memory_order_relaxed);
}
// The marked units in `mask` can be reached again. Returns the units that stay marked. A fault handler: nothing allocated.
std::uint32_t PinUnmark(SparseRange& range, std::size_t slot, std::uint32_t mask, PinBack why) noexcept {
    PinTable* const table = pin_table.load(std::memory_order_acquire);
    if (table == nullptr) return 0;
    const std::uint32_t marked = table->marks[slot].load(std::memory_order_relaxed);
    mask &= marked;
    if (mask == 0) return marked;
    DropSlotAliases(range, slot); // (the window shows the slot without them; shown again by its next faults)
    const std::uint32_t now = ColdNow();
#ifdef PS5_NATIVE
    const std::uintptr_t at = SlotAddress(range, slot);
    for (std::uint32_t each = mask; each != 0; each &= each - 1) {
        const auto u = static_cast<std::size_t>(__builtin_ctz(each));
        const std::uintptr_t unit_at = at + u * SwapUnit;
        const std::int64_t physical = range.physical[slot] + static_cast<std::int64_t>(u * SwapUnit);
        PinUnit& unit = table->units[slot * SwapUnits + u];
        // (Read-only first: what differs now was written while nothing the service knows of could.)
        if (!PinMap(unit_at, SwapUnit, PROT_READ, physical)) std::abort();
        if (PinHash(reinterpret_cast<const std::uint8_t*>(unit_at)) != unit.hash) PinChanged(unit_at);
        if ((marked & ~mask) != 0 && !PinMap(unit_at, SwapUnit, PROT_READ | PROT_WRITE, physical)) std::abort();
        pin_counts.back[unit.hash == PinZero ? 0 : 1][why].fetch_add(1, std::memory_order_relaxed);
        if (why == PinRead || why == PinWrite) {
            pin_counts.readers[SwapThreadClass()].fetch_add(1, std::memory_order_relaxed);
            const std::uint32_t age = now - unit.marked;
            if (age < 60) pin_counts.soon[age < 10 ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
        }
        unit.hash = 0; // (looked at anew: marked again only after as long as at first)
    }
    // None marked any more: one mapping again.
    if ((marked & ~mask) == 0 && !MapSlot(at, PROT_READ | PROT_WRITE, range.physical[slot])) std::abort();
#else
    (void)now, (void)why;
#endif
    table->marks[slot].store(marked & ~mask, std::memory_order_relaxed);
    return marked & ~mask;
}
void PinMakeWhole(SparseRange& range, std::size_t slot) noexcept {
    (void)PinUnmark(range, slot, 0xFFFFFFFFu, PinService);
    range.state[slot].store(SlotOwn | SlotLock, std::memory_order_relaxed); // (still locked)
}
// The window's view of a Holed slot: its block, but for the marked units, which show nothing (a touch faults, and asks for them).
[[maybe_unused]] bool PinMapAround(std::uintptr_t at, int protection, std::int64_t physical, std::uint32_t marked) noexcept {
#ifdef PS5_NATIVE
    for (std::size_t first = 0; first < SwapUnits;) {
        const std::uint32_t away = marked >> first & 1;
        std::size_t end = first + 1;
        while (end < SwapUnits && (marked >> end & 1) == away) ++end;
        const std::size_t bytes = (end - first) * SwapUnit;
        void* const want = reinterpret_cast<void*>(at + first * SwapUnit);
        void* address = want;
        if (away != 0) {
            VoidWindowRegion(at + first * SwapUnit, bytes);
        } else if (sceKernelMapDirectMemory(&address, bytes, protection, MAP_FIXED, physical + static_cast<std::int64_t>(first * SwapUnit),
                                            FinePage) != 0 || address != want) {
            VoidWindowRegion(at);
            return false;
        }
        first = end;
    }
    return true;
#else
    (void)at, (void)protection, (void)physical, (void)marked;
    return false;
#endif
}

// Blocks packing freed, kept for unpacking (KeepForUnpack below).
constexpr std::size_t UnpackKeepBlocks = 256;
std::int64_t unpack_keep[UnpackKeepBlocks];
std::atomic<std::size_t> unpack_keep_count{0};
std::atomic_flag unpack_keep_lock = ATOMIC_FLAG_INIT;
#ifdef PS5_NATIVE
// A zeroed block from the reserve (the pool refused one).
bool ReserveBlock(std::int64_t* physical) noexcept {
    Spin(reserve_lock);
    const std::size_t count = reserve_count.load(std::memory_order_relaxed);
    const bool ok = count > 0;
    if (ok) {
        *physical = reserve[count - 1];
        reserve_count.store(count - 1, std::memory_order_relaxed);
    }
    reserve_lock.clear(std::memory_order_release);
    if (ok) counters.reserve_used.fetch_add(1, std::memory_order_relaxed);
    return ok;
}
// Zeroed blocks into the reserve until it holds `blocks` (at most ReserveBlocks) or the pool says no.
std::atomic<std::uint64_t> reserve_hold_ns{0}; // no refill before this (CLOCK_MONOTONIC): GiveBackIdleBlocks
void FillReserve(std::size_t blocks = ReserveTarget()) noexcept {
    // What a request for memory was just given from here is left in the pool for its taker: refilled
    // 100 ms later, the same 94 MiB went back and forth thirty times while the heap's allocation,
    // which had asked for them, failed.
    if (SwapNow() < reserve_hold_ns.load(std::memory_order_relaxed)) return;
    blocks = std::min(blocks, ReserveTarget());
    for (;;) {
        Spin(reserve_lock);
        const bool full = reserve_count.load(std::memory_order_relaxed) >= blocks;
        reserve_lock.clear(std::memory_order_release);
        if (full) return;
        std::int64_t physical = -1;
        if (!ZeroedBlock(&physical)) return;
        Spin(reserve_lock);
        const std::size_t count = reserve_count.load(std::memory_order_relaxed);
        if (count < blocks) {
            reserve[count] = physical;
            reserve_count.store(count + 1, std::memory_order_relaxed);
            physical = -1;
        }
        reserve_lock.clear(std::memory_order_release);
        if (physical >= 0 && sceKernelReleaseDirectMemory(physical, SparseSlot) != 0) std::abort();
    }
}
// Blocks packing freed, kept for unpacking only (an unpack overwrites the whole block, so they are
// not zeroed). A burst of packing under a short pool is followed by reads of some of those slots: a
// read whose unpack found no block waited in its fault handler for up to 2 s, and with dozens of them
// the threads the GPU's work waits on stalled until the driver declared the device lost (a racing game:
// every GPU hang came seconds after ~1.3 GB was packed). EDEN_CRAM_UNPACK_KEEP_MIB (default
// 256, at most 512) sets how many are kept.
std::size_t UnpackKeepTarget() noexcept {
    // (EglantinePS5) Read each time, like ReserveTarget: a game's own default is set when it launches.
    const char* value = std::getenv("EDEN_CRAM_UNPACK_KEEP_MIB");
    const std::size_t mib = value != nullptr ? std::strtoull(value, nullptr, 10) : 256;
    return std::min(UnpackKeepBlocks, mib / (SparseSlot >> 20));
}
bool KeepForUnpack(std::int64_t physical) noexcept {
    Spin(unpack_keep_lock);
    const std::size_t count = unpack_keep_count.load(std::memory_order_relaxed);
    const bool kept = count < UnpackKeepTarget();
    if (kept) {
        unpack_keep[count] = physical;
        unpack_keep_count.store(count + 1, std::memory_order_relaxed);
    }
    unpack_keep_lock.clear(std::memory_order_release);
    return kept;
}
bool UnpackBlock(std::int64_t* physical) noexcept {
    Spin(unpack_keep_lock);
    const std::size_t count = unpack_keep_count.load(std::memory_order_relaxed);
    const bool ok = count > 0;
    if (ok) {
        *physical = unpack_keep[count - 1];
        unpack_keep_count.store(count - 1, std::memory_order_relaxed);
    }
    unpack_keep_lock.clear(std::memory_order_release);
    return ok;
}
void EmptyUnpackKeep() noexcept {
    Spin(unpack_keep_lock);
    for (std::size_t i = 0; i < unpack_keep_count.load(std::memory_order_relaxed); ++i)
        if (sceKernelReleaseDirectMemory(unpack_keep[i], SparseSlot) != 0) std::abort();
    unpack_keep_count.store(0, std::memory_order_relaxed);
    unpack_keep_lock.clear(std::memory_order_release);
}
// ---- (EglantinePS5) The frame path's blocks: EDEN_POOL_FRAME_MIB (default 0: none; headless/main.cpp sets 128 for an adventure game) ----
// The pool reserve (EDEN_POOL_RESERVE_MIB) goes to whoever the pool refuses, the guest's memory and the heap as well, and a tenth of it a second
// through the pool's floor: in run 417a it was at 0 when an area's load had taken 2.4 GiB within 20 s, and the replay thread packed guest
// memory itself for its images, 1.3 s in one frame. These blocks go only to a renderer's request (eden_memory_recover), as many as its allocation
// lacks, before it packs anything. The keeper makes them up on its own thread: from the pool while that has room, and first of all from what it packs
// (KeepForFrame), which so cannot be taken by others on its way. What would end the game without them (a guest write, the heap) gets them last.
constexpr std::size_t FrameKeepMost = 256;
std::int64_t frame_keep[FrameKeepMost];
std::atomic<std::size_t> frame_keep_count{0};
std::atomic_flag frame_keep_lock = ATOMIC_FLAG_INIT;
std::atomic<std::uint64_t> frame_keep_given{0}, frame_keep_served{0}, frame_keep_short{0}, frame_keep_saved{0}, frame_keep_there{0};
bool packing_for_keeper = false; // (pack_mutex) RecoverMemory runs for the keeper
std::size_t FrameKeepTarget() noexcept { // (read each time: a per-title default)
    const char* const value = std::getenv("EDEN_POOL_FRAME_MIB");
    return value != nullptr ? std::min<std::size_t>(std::strtoull(value, nullptr, 10) / 2, FrameKeepMost) : 0;
}
bool KeepForFrame(std::int64_t physical) noexcept {
    const std::size_t target = FrameKeepTarget();
    Spin(frame_keep_lock);
    const std::size_t count = frame_keep_count.load(std::memory_order_relaxed);
    const bool kept = count < target;
    if (kept) frame_keep[count] = physical, frame_keep_count.store(count + 1, std::memory_order_relaxed);
    frame_keep_lock.clear(std::memory_order_release);
    return kept;
}
// Up to `bytes` of them back to the pool; with `whole` only if there are that many. A fault handler too.
std::size_t FrameKeepGive(std::size_t bytes, bool whole) noexcept {
    const std::size_t blocks = (bytes + SparseSlot - 1) / SparseSlot;
    if (whole && frame_keep_count.load(std::memory_order_relaxed) < blocks) return 0;
    std::size_t given = 0;
    while (given < blocks) {
        std::int64_t physical = -1;
        Spin(frame_keep_lock);
        if (const std::size_t count = frame_keep_count.load(std::memory_order_relaxed); count > 0)
            physical = frame_keep[count - 1], frame_keep_count.store(count - 1, std::memory_order_relaxed);
        frame_keep_lock.clear(std::memory_order_release);
        if (physical < 0) break;
        if (sceKernelReleaseDirectMemory(physical, SparseSlot) != 0) std::abort();
        ++given;
    }
    return given * SparseSlot;
}
// The keeper: from what the pool has free above `above`, 32 MiB a look at most. What it took.
std::size_t FrameKeepFill(std::size_t free_pieces, std::size_t above) noexcept {
    std::size_t took = 0;
    const std::size_t target = FrameKeepTarget();
    while (frame_keep_count.load(std::memory_order_relaxed) > target && FrameKeepGive(SparseSlot, false) != 0) {} // (the next game's is less)
    while (took < (std::size_t{32} << 20) && free_pieces >= above + took + SparseSlot && frame_keep_count.load(std::memory_order_relaxed) < target) {
        std::int64_t physical = -1;
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), SparseSlot, SparseSlot, 12, &physical) != 0) break;
        if (!KeepForFrame(physical)) {
            if (sceKernelReleaseDirectMemory(physical, SparseSlot) != 0) std::abort();
            break;
        }
        took += SparseSlot;
    }
    return took;
}
void EmptyReserve() noexcept {
    EmptyUnpackKeep();
    (void)FrameKeepGive(FrameKeepMost * SparseSlot, false);
    Spin(reserve_lock);
    for (std::size_t i = 0; i < reserve_count.load(std::memory_order_relaxed); ++i)
        if (sceKernelReleaseDirectMemory(reserve[i], SparseSlot) != 0) std::abort();
    reserve_count.store(0, std::memory_order_relaxed);
    reserve_lock.clear(std::memory_order_release);
}
#endif

// One more slot shows `physical`; the first one makes it a shared block. False when the table is full.
bool ShareBlock(std::int64_t physical) noexcept {
    Spin(shared_lock);
    std::size_t free_entry = SharedBlocks;
    bool done = false;
    for (std::size_t i = 0; i < SharedBlocks && !done; ++i) {
        if (shared_refs[i] > 0 && shared_block[i] == physical) {
            ++shared_refs[i];
            done = true;
        } else if (shared_refs[i] == 0 && free_entry == SharedBlocks) {
            free_entry = i;
        }
    }
    if (!done && free_entry < SharedBlocks) {
        shared_block[free_entry] = physical;
        shared_refs[free_entry] = 1;
        done = true;
    }
    shared_lock.clear(std::memory_order_release);
    return done;
}
// One slot less shows `physical`: the references left (0: the block is no longer shown).
int UnshareBlock(std::int64_t physical) noexcept {
    Spin(shared_lock);
    int left = 0;
    for (std::size_t i = 0; i < SharedBlocks; ++i)
        if (shared_refs[i] > 0 && shared_block[i] == physical) {
            left = --shared_refs[i];
            break;
        }
    shared_lock.clear(std::memory_order_release);
    return left;
}

