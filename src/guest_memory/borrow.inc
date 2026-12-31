// SPDX-License-Identifier: GPL-3.0-or-later
// borrow.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// A packed slot comes back: lent a block while the renderer reads it (EDEN_CRAM_BORROW_MIB), one unit at a time (UnitBack), or whole (UnpackUnits).
// Owns: the blocks lent and their order; the prefetch queue (PrefetchQueueSlot; its threads are in ahead.inc).
// Lock: the slot's; a spin lock for the list of lent blocks and one for the queue.
// Called by: the fault handler, on the thread that faulted, and the threads of ahead.inc.

#ifdef PS5_NATIVE
// ---- (EglantinePS5) Borrowed blocks: a packed slot the renderer only reads ----
// (EDEN_CRAM_BORROW_MIB, default 0: off, as before; at most 512; headless/main.cpp sets 128 for a sports game)
// A new texture's storage is read once, for its upload. Where it lay in packed slots, each read made its whole slot Own: in run
// run 378 the tennis match's load brought 723 slots (1,446 MiB) back for the renderer's threads within its worst 30 s, beside the
// images made from them, and the replay thread waited 8.8 s for memory. So a read by a renderer's thread of a slot in
// units shows it a block of its own, read-only, while the slot stays Packed and keeps all it holds: nothing to pack again. The
// blocks are at most that many MiB: past it the longest borrowed is taken from its slot for the next one, and all go back
// two seconds after the last was lent, or when memory is asked for (GiveBackIdleBlocks). A read of a slot whose block was taken
// faults and borrows again. Anything else that wants the slot finds it Packed: UnpackUnits then makes the borrowed block its own
// (the bytes are the same: nobody could write them). The entries change under the slot's lock and borrow_lock; a slot
// is only ever tried for from here (a fault handler holds another one).
constexpr std::size_t BorrowBlocks = 256;
struct Borrowed {
    std::uint32_t slot;
    std::int64_t physical;
};
Borrowed borrowed[BorrowBlocks]; // the longest borrowed first
std::atomic<std::size_t> borrow_count{0};
std::atomic_flag borrow_lock = ATOMIC_FLAG_INIT;
std::atomic<std::uint64_t> borrow_last_ns{0}, borrow_made{0}, borrow_owned{0}, borrow_taken{0};
std::size_t BorrowTarget() noexcept { // (read each time: a title's own setting is made when it launches)
    return std::min(BorrowBlocks, EnvOr("EDEN_CRAM_BORROW_MIB", 0) / (SparseSlot >> 20));
}
bool IsBorrowed(std::size_t slot) noexcept {
    if (borrow_count.load(std::memory_order_acquire) == 0) return false;
    Spin(borrow_lock);
    bool found = false;
    for (std::size_t i = 0; i < borrow_count.load(std::memory_order_relaxed) && !found; ++i) found = borrowed[i].slot == slot;
    borrow_lock.clear(std::memory_order_release);
    return found;
}
// The slot's borrowed block, no longer noted as such; -1 for none (the slot is locked).
std::int64_t BorrowRemove(std::size_t slot) noexcept {
    if (borrow_count.load(std::memory_order_acquire) == 0) return -1;
    std::int64_t physical = -1;
    Spin(borrow_lock);
    const std::size_t count = borrow_count.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < count; ++i) {
        if (borrowed[i].slot != slot) continue;
        physical = borrowed[i].physical;
        std::memmove(&borrowed[i], &borrowed[i + 1], (count - 1 - i) * sizeof(Borrowed));
        borrow_count.store(count - 1, std::memory_order_release);
        break;
    }
    borrow_lock.clear(std::memory_order_release);
    if (physical >= 0) guest_committed.fetch_sub(SparseSlot, std::memory_order_relaxed);
    return physical;
}
bool BorrowNote(std::size_t slot, std::int64_t physical) noexcept {
    Spin(borrow_lock);
    const std::size_t count = borrow_count.load(std::memory_order_relaxed);
    const bool room = count < BorrowBlocks;
    if (room) {
        borrowed[count] = {static_cast<std::uint32_t>(slot), physical};
        borrow_count.store(count + 1, std::memory_order_release);
    }
    borrow_lock.clear(std::memory_order_release);
    if (room) guest_committed.fetch_add(SparseSlot, std::memory_order_relaxed);
    return room;
}
// (EglantinePS5, EDEN_CRAM_AHEAD_KEEP, default 1; 0: as before) The unpack-ahead list's reader ("Unpack ahead", far below) as anyone may ask for it,
// a fault handler too: a table with the reader's first place at each slot (high half) and its last (+ 1; 0: it reads none of it), its place now, the
// place the look-ahead's window ends at, and whether a list is under way. (The last place: one slot holds many textures, and the reader is not done with
// it at the second. The window: a block that still shows a slot of the list's far end, lent for the list before, would be kept from the slots before it
// for as long.) Hints: they choose which lent block goes first, never whether one may go.
std::atomic<std::atomic<std::uint64_t>*> ahead_last{nullptr};
std::atomic<std::size_t> ahead_last_slots{0};
std::atomic<std::uint32_t> ahead_read_now{0}, ahead_soon{0};
std::atomic<bool> ahead_reading{false};
bool AheadWants(std::size_t slot) noexcept { // the reader is at this slot, or comes to it within the window
    if (!ahead_reading.load(std::memory_order_acquire) || slot >= ahead_last_slots.load(std::memory_order_acquire)) return false;
    const std::atomic<std::uint64_t>* const table = ahead_last.load(std::memory_order_acquire);
    const std::uint64_t places = table != nullptr ? table[slot].load(std::memory_order_relaxed) : 0;
    return static_cast<std::uint32_t>(places) > ahead_read_now.load(std::memory_order_relaxed) && places >> 32 <= ahead_soon.load(std::memory_order_relaxed);
}
// (EglantinePS5, measurement) The renderer's threads' own unpacks and wakes while a list is under way (the hitch report: eden_guest_ahead_faults): in slots
// the list has nothing in (faults, ns), in slots it has (faults, ns), and of both those that waited for a thread at the slot (faults, ns of the wait).
std::atomic<std::uint64_t> ahead_missed[6];
void AheadNoteFault(std::size_t slot, std::uint64_t ns, bool waited, std::uint64_t wait_ns) noexcept { // (a fault handler)
    if (!ahead_reading.load(std::memory_order_acquire) || slot >= ahead_last_slots.load(std::memory_order_acquire)) return;
    const std::atomic<std::uint64_t>* const table = ahead_last.load(std::memory_order_acquire);
    const unsigned on = table != nullptr && table[slot].load(std::memory_order_relaxed) != 0 ? 2 : 0;
    ahead_missed[on].fetch_add(1, std::memory_order_relaxed);
    ahead_missed[on + 1].fetch_add(ns, std::memory_order_relaxed);
    if (!waited) return;
    ahead_missed[4].fetch_add(1, std::memory_order_relaxed);
    ahead_missed[5].fetch_add(wait_ns, std::memory_order_relaxed);
}
bool AheadComing(std::size_t slot) noexcept { // the reader has still to come to this slot, or is at it, however far it is
    if (!ahead_reading.load(std::memory_order_acquire) || slot >= ahead_last_slots.load(std::memory_order_acquire)) return false;
    const std::atomic<std::uint64_t>* const table = ahead_last.load(std::memory_order_acquire);
    return table != nullptr && static_cast<std::uint32_t>(table[slot].load(std::memory_order_relaxed)) > ahead_read_now.load(std::memory_order_relaxed);
}
// The longest borrowed block whose slot nobody holds, taken from it; -1 for none.
// (EglantinePS5) First one the list's reader is done with (AheadWants): with few blocks lent, the longest borrowed is the one unpacked ahead for the
// slot the reader comes to next. In run 390m's 2.2 s frame the unpack-ahead threads lent 205 blocks and the replay thread's own faults 650 more, for
// 552 slots. `spare`: only such a one.
std::int64_t BorrowTakeOldest(SparseRange& range, bool spare = false) noexcept {
    bool done_only = ahead_reading.load(std::memory_order_acquire);
    for (std::size_t at = 0;; ++at) {
        Spin(borrow_lock);
        const bool more = at < borrow_count.load(std::memory_order_relaxed);
        const std::size_t slot = more ? borrowed[at].slot : 0;
        borrow_lock.clear(std::memory_order_release);
        if (!more) {
            if (!done_only || spare) return -1;
            done_only = false; // (none: any of them, from the longest borrowed on)
            at = static_cast<std::size_t>(-1);
            continue;
        }
        if (done_only && AheadWants(slot)) continue;
        if (!TryLockSlot(range, slot)) continue;
        const std::uint8_t state = SlotState(range, slot);
        std::int64_t physical = -1;
        if (IsBorrowed(slot)) { // (still: another thread may have changed it before the lock)
            const int reserved = ReserveOver(reinterpret_cast<void*>(SlotAddress(range, slot)), SparseSlot, SparseSlot);
            if (reserved == 0) std::abort(); // unmapped and not reserved
            if (reserved == 1) physical = BorrowRemove(slot);
        }
        UnlockSlot(range, slot, state);
        if (physical >= 0) {
            borrow_taken.fetch_add(1, std::memory_order_relaxed);
            return physical;
        }
    }
}
// (EDEN_CRAM_BORROW_KEEP_MIB, default 0; headless/main.cpp sets 32 for a sports game) Lent blocks a request for an image does not take. Every
// request took them all first, for images refused all the same, and the next storage read then found no block to lend and none in the pool: in run 381
// the tennis match's load read 1,327 packed slots at 12.8 ms each, against 1.4 ms in run 380. Part of EDEN_CRAM_BORROW_MIB, not beside it; the heap's
// and the guest's writes' requests take them still.
std::size_t BorrowKeep() noexcept { return std::min(BorrowTarget(), EnvOr("EDEN_CRAM_BORROW_KEEP_MIB", 0) / (SparseSlot >> 20)); }
// Borrowed blocks go back to the pool until `bytes` did, or `keep` are left. Returns what went back.
std::size_t BorrowGive(std::size_t bytes, std::size_t keep = 0) noexcept {
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    std::size_t freed = 0;
    while (range != nullptr && freed < bytes && borrow_count.load(std::memory_order_acquire) > keep) {
        const std::int64_t physical = BorrowTakeOldest(*range);
        if (physical < 0) break;
        if (sceKernelReleaseDirectMemory(physical, SparseSlot) != 0) std::abort();
        freed += SparseSlot;
    }
    return freed;
}
// (The keeper's thread, five times a second.)
void BorrowExpire() noexcept {
    if (borrow_count.load(std::memory_order_acquire) != 0 &&
        SwapNow() - borrow_last_ns.load(std::memory_order_relaxed) > 2'000'000'000ull)
        (void)BorrowGive(BorrowBlocks * SparseSlot);
}
#endif

// A slot in units gives up all it holds: its units of memory and its packed piece (the slot is
// locked, and its units are mapped nowhere any more, or its range is going).
void UnitForget(std::size_t slot) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table == nullptr || unit_slots == nullptr || swap_units == nullptr) return;
#ifdef PS5_NATIVE
    if (const std::int64_t lent = BorrowRemove(slot); lent >= 0 && sceKernelReleaseDirectMemory(lent, SparseSlot) != 0) std::abort();
    UnitSlot& state = unit_slots[slot];
    for (std::size_t unit = 0; unit < SwapUnits; ++unit)
        if (state.here >> unit & 1) (void)UnitGive(swap_units[slot * SwapUnits + unit] & UnitIndex);
    guest_committed.fetch_sub(static_cast<std::size_t>(__builtin_popcount(state.here)) * SwapUnit, std::memory_order_relaxed);
    state = {};
#endif
    if (table[slot].data != nullptr) {
        packed_bytes.fetch_sub(table[slot].size, std::memory_order_relaxed);
        StoreRelease(table[slot].data, table[slot].size);
    }
    packed_count.fetch_sub(1, std::memory_order_relaxed);
    std::memset(swap_units + slot * SwapUnits, 0, SwapUnits * sizeof(std::uint32_t));
    table[slot] = {};
}

#ifdef PS5_NATIVE
// (EDEN_CRAM_PIN_QUIET) A unit of a pinned slot has its memory: the window's regions that show the whole slot show it too (they had nothing there;
// AliasGuestSlot takes such a region as shown). A region in pieces gets its pieces by its own faults. Slot locked.
void WindowShowUnit(SparseRange& range, std::size_t slot, std::size_t unit, std::int64_t physical) noexcept {
    if (!range.guest || !range.aliases) return;
    for (unsigned i = 0; i < AliasesPerSlot; ++i) {
        auto& alias = range.aliases[slot * AliasesPerSlot + i];
        if (!alias || (alias & AliasSmall) != 0) continue;
        const std::uintptr_t region = alias & ~AliasFlags;
        void* const want = reinterpret_cast<void*>(region + unit * SwapUnit);
        void* address = want;
        Eden::Fastmem::WindowCall call{Eden::Fastmem::CallShowPieces};
        if (sceKernelMapDirectMemory(&address, SwapUnit, (alias & AliasReadOnly) != 0 ? PROT_READ : PROT_READ | PROT_WRITE, MAP_FIXED, physical,
                                     FinePage) == 0 && address == want)
            continue;
        VoidWindowRegion(region);
        alias = 0;
        aliases_dropped.fetch_add(1, std::memory_order_relaxed);
    }
}
bool UnpackSlot(SparseRange& range, std::size_t slot, std::uint8_t* to, bool for_write) noexcept;
bool UnpackUnits(SparseRange& range, std::size_t slot, std::uint8_t* to, bool speculative = false) noexcept;
// A touch of a slot in units, at `address` (a fault handler; the slot is locked): the unit touched
// gets its memory back, and its access. *to: the slot's state afterwards. *shown_read_only: it was a
// read of a unit of zeroes, which shows the zero block now; a write there faults once more. False
// when the pool had no block for a new slab (the caller waits and asks again).
// (EglantinePS5) `spare`: only into a unit free in the slabs there are (EDEN_CRAM_BACK_RUN).
bool UnitBack(SparseRange& range, std::size_t slot, std::uintptr_t address, bool write, std::uint8_t* to,
              bool* shown_read_only, bool spare = false) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    *to = SlotPacked;
    // The fastmem window shows whole blocks: once it is in use, the slot comes back whole. (The
    // range's table of aliases is no sign of it: every guest range has one.)
    // (EglantinePS5: nor in units where the renderer borrows a block for it, mapped over all of it.)
    // (EDEN_CRAM_PIN_UNITS: a pinned slot is never made whole, and the window shows it in units.)
    const bool pinned = SlotPinned(slot);
    if (!pinned && (window_seen.load(std::memory_order_relaxed) || IsBorrowed(slot))) return UnpackSlot(range, slot, to, false);
    const std::uint64_t start = SwapNow();
    const std::uintptr_t at = SlotAddress(range, slot);
    const std::size_t unit = (address - at) / SwapUnit;
    const std::uintptr_t unit_at = at + unit * SwapUnit;
    const std::uint32_t bit = 1u << unit;
    UnitSlot& state = unit_slots[slot];
    std::uint32_t& record = swap_units[slot * SwapUnits + unit];
    if (state.here & bit) {
        // It has its memory: mapped again if it was idle (else another thread came first).
        if (state.idle & bit) {
            if (!MapUnit(unit_at, PROT_READ | PROT_WRITE, UnitPhysical(record & UnitIndex))) std::abort();
            state.idle &= ~bit;
            if (unit_poor != nullptr) unit_poor[slot] = 0; // it may be written now
            NoteTouched(slot);
            unit_woken.fetch_add(1, std::memory_order_relaxed);
            // (All 32 have memory and the block for the whole slot was not to be had then.)
            if (state.here == 0xFFFFFFFFu && !pinned) (void)UnpackSlot(range, slot, to, true);
        }
        return true;
    }
    // Zeroes that are only read are the zero block's, as a slot of zeroes is.
    if (record == UnitZero && !write) {
        if (!MapUnit(unit_at, PROT_READ, zero_block)) std::abort();
        unit_zero_reads.fetch_add(1, std::memory_order_relaxed);
        *shown_read_only = true;
        return true;
    }
    std::uint32_t index = 0;
    if (!UnitTake(&index, spare ? UnitSlabs - 1 : UnitSlabs)) return false;
    const SlotIoScope io{slot, 2, StoreRecord(record)}; // (EglantinePS5: what a fault waiting for this slot waits for)
    if (!UnitFill(UnitView(index), record, unit_bytes[slot * SwapUnits + unit], static_cast<const std::uint8_t*>(table[slot].data))) {
        Note("EDEN_CRAM a unit's data did not come back as it went\n");
        std::abort(); // the guest's data is gone: never carry on
    }
    // (The window shows nothing where the unit is, or zeroes: those have to go.)
    if (pinned && (!PinQuiet() || (state.window_zero & bit) != 0)) {
        if (PinQuiet() && PinParts() && state.here != 0) { // (some have memory, this one does not)
            DropSlotUnits(range, slot, bit);
            state.window_zero &= ~bit;
        } else {
            DropSlotAliases(range, slot);
            state.window_zero = 0;
        }
        pin_back_voids.fetch_add(1, std::memory_order_relaxed);
    }
    if (!MapUnit(unit_at, PROT_READ | PROT_WRITE, UnitPhysical(index))) {
        (void)UnitGive(index);
        return false;
    }
    if (record != UnitZero && (record & UnitPacked)) {
        // Its bytes in the slot's piece are dead; the piece goes when all of it is.
        state.dead += unit_bytes[slot * SwapUnits + unit];
        if (state.dead >= table[slot].size) {
            packed_bytes.fetch_sub(table[slot].size, std::memory_order_relaxed);
            StoreRelease(table[slot].data, table[slot].size);
            table[slot].data = nullptr;
            table[slot].size = 0;
            state.dead = 0;
        }
    }
    unit_bytes[slot * SwapUnits + unit] = 0;
    record = UnitHere | index;
    slab_owner[index] = static_cast<std::uint32_t>(slot * SwapUnits + unit + 1);
    state.here |= bit;
    if (pinned) {
        pin_backs.fetch_add(1, std::memory_order_relaxed);
        PinNoteBack(slot, unit, ColdNow());
        if (PinQuiet()) WindowShowUnit(range, slot, unit, UnitPhysical(index));
    }
    guest_committed.fetch_add(SwapUnit, std::memory_order_relaxed);
    NoteTouched(slot);
    unit_backs.fetch_add(1, std::memory_order_relaxed);
    unit_back_ns.fetch_add(SwapNow() - start, std::memory_order_relaxed);
    // All of it has memory again: one block, and one mapping (a copy, nothing is read).
    if (state.here == 0xFFFFFFFFu && !pinned) (void)UnpackSlot(range, slot, to, true);
    return true;
}

// (EDEN_CRAM_BACK_RUN) A fault brought `unit` of a pinned slot back: the packed ones after it too, when it follows the last one. Slot locked.
void UnitsBackNext(SparseRange& range, std::size_t slot, std::size_t unit) noexcept {
    const std::size_t most = BackRun();
    if (most == 0 || !SlotPinned(slot)) return;
    UnitSlot& state = unit_slots[slot];
    const std::uint32_t now = ColdNow();
    std::size_t last = unit;
    if (unit != 0 && state.back_next == unit && now - state.back_at <= 1) {
        for (std::size_t next = unit + 1; next <= unit + most && next < SwapUnits; ++next) {
            const std::uint32_t record = swap_units[slot * SwapUnits + next];
            if ((state.here >> next & 1) != 0 || record == UnitZero || (record & UnitPacked) == 0 || UnitsFree() < 8) break;
            std::uint8_t to = SlotPacked; // (stays so: the slot is pinned)
            bool read_only = false;
            if (!UnitBack(range, slot, SlotAddress(range, slot) + next * SwapUnit, false, &to, &read_only, true)) break;
            pin_back_next.fetch_add(1, std::memory_order_relaxed);
            last = next;
        }
    }
    state.back_next = static_cast<std::uint32_t>(last + 1);
    state.back_at = now;
}

// All of a slot in units into `view` (the slot is locked, and none of its units can be written).
void UnitsGather(std::size_t slot, std::uint8_t* view) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    const UnitSlot& state = unit_slots[slot];
    // (EglantinePS5) The units in the swap store: read last, a run of them at a time (EDEN_SWAP_READ_BATCH: UnitsFromStore).
    std::uint32_t from_store = 0;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit)
        if (!(state.here >> unit & 1) && StoreRecord(swap_units[slot * SwapUnits + unit])) from_store |= 1u << unit;
    const SlotIoScope io{slot, 2, from_store != 0};
    const bool batch = ReadBatchOn();
    std::uint32_t packed = 0; // (EDEN_CRAM_GANG: these last, with other threads' help; without helpers each at its turn, as before)
    if (gang_ready.load(std::memory_order_relaxed) && table[slot].data != nullptr)
        for (std::size_t unit = 0; unit < SwapUnits; ++unit)
            if (const std::uint32_t record = swap_units[slot * SwapUnits + unit]; !(state.here >> unit & 1) && record != UnitZero && (record & UnitPacked) != 0)
                packed |= 1u << unit;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        auto* const out = view + unit * SwapUnit;
        const std::uint32_t record = swap_units[slot * SwapUnits + unit];
        if (state.here >> unit & 1) {
            std::memcpy(out, UnitView(record & UnitIndex), SwapUnit);
        } else if ((batch && (from_store >> unit & 1)) || (packed >> unit & 1)) {
            // (below, in runs, or with help)
        } else if (!UnitFill(out, record, unit_bytes[slot * SwapUnits + unit], static_cast<const std::uint8_t*>(table[slot].data))) {
            Note("EDEN_CRAM a unit's data did not come back as it went\n");
            std::abort(); // the guest's data is gone: never carry on
        }
    }
    if ((packed != 0 && !GangUnpack(swap_units + slot * SwapUnits, unit_bytes + slot * SwapUnits, static_cast<const std::uint8_t*>(table[slot].data), view, packed)) ||
        (batch && from_store != 0 && !UnitsFromStore(view, swap_units + slot * SwapUnits, from_store))) {
        Note("EDEN_CRAM a unit's data did not come back as it went\n");
        std::abort(); // the guest's data is gone: never carry on
    }
}
// (EglantinePS5, EDEN_CRAM_BORROW_MIB) A renderer's read of a slot in units, or its prefetch (`speculative`: no block is taken
// from another slot): a block shown read-only, the slot stays Packed (it is locked). False: it comes back as any other.
// `ahead`: for the unpack-ahead threads (EDEN_CRAM_AHEAD): a free block of the pool or the longest borrowed one, none kept for faults.
// `lent_only`: only the longest borrowed one.
// (EglantinePS5) `ahead` takes no block the list's reader has still to come to (EDEN_CRAM_AHEAD_KEEP).
bool AheadKeep() noexcept { return EnvOr("EDEN_CRAM_AHEAD_KEEP", 1) != 0; } // (not from a fault handler)
bool BorrowSlot(SparseRange& range, std::size_t slot, bool speculative = false, bool ahead = false, bool lent_only = false) noexcept {
    const std::size_t target = BorrowTarget();
    if (target == 0 || &range != service_range.load(std::memory_order_acquire)) return false;
    if (IsBorrowed(slot)) return true;
    if (SlotPinned(slot)) return false; // (EDEN_CRAM_PIN_UNITS: the GPU may write it)
    if ((unit_slots[slot].here & ~unit_slots[slot].idle) != 0) return false; // (some of it is mapped, and may be written)
    const bool room = borrow_count.load(std::memory_order_relaxed) < target;
    if (speculative && !room) return false;
    std::int64_t physical = -1;
    if (!room || lent_only || (eden_direct_low(SparseSlot, SparseSlot, 12, &physical) != 0 && (speculative || ahead || !UnpackBlock(&physical))))
        physical = speculative ? -1 : BorrowTakeOldest(range, ahead && AheadKeep());
    if (physical < 0) return false;
    void* const view = MapView(physical, SparseSlot, PROT_READ | PROT_WRITE, SparseSlot);
    if (view == nullptr) {
        (void)sceKernelReleaseDirectMemory(physical, SparseSlot);
        return false;
    }
    UnitsGather(slot, static_cast<std::uint8_t*>(view));
    UnmapView(view, SparseSlot);
    // (Noted first: the note can be refused, and what is mapped must be noted.)
    if (!BorrowNote(slot, physical)) {
        (void)sceKernelReleaseDirectMemory(physical, SparseSlot);
        return false;
    }
    if (!MapSlot(SlotAddress(range, slot), PROT_READ, physical)) {
        (void)BorrowRemove(slot);
        (void)sceKernelReleaseDirectMemory(physical, SparseSlot);
        return false;
    }
    borrow_last_ns.store(SwapNow(), std::memory_order_relaxed);
    borrow_made.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// A slot in units -> Own: a block of its own with every unit's bytes in it (the slot is locked).
// (EglantinePS5) `speculative`: a prefetch (PrefetchSlot), which takes a block only where the pool has one, never the blocks kept
// for unpacking or the guest's reserve: those are for the faults.
bool UnpackUnits(SparseRange& range, std::size_t slot, std::uint8_t* to, bool speculative) noexcept {
    if (SlotPinned(slot)) return false; // (EDEN_CRAM_PIN_UNITS: its units stay where the GPU has them)
    const std::uintptr_t at = SlotAddress(range, slot);
    UnitSlot& state = unit_slots[slot];
    // (EglantinePS5, EDEN_CRAM_BORROW_MIB: all its bytes are in the block it shows, which becomes its own.)
    if (IsBorrowed(slot)) {
        if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_READ | PROT_WRITE) != 0) return false;
        const std::int64_t lent = BorrowRemove(slot);
        UnitForget(slot);
        range.physical[slot] = lent;
        NoteTouched(slot);
        guest_committed.fetch_add(SparseSlot, std::memory_order_relaxed);
        unpacks.fetch_add(1, std::memory_order_relaxed);
        unit_whole.fetch_add(1, std::memory_order_relaxed);
        borrow_owned.fetch_add(1, std::memory_order_relaxed);
        *to = SlotOwn;
        return true;
    }
    std::int64_t physical = -1;
    if (eden_direct_low(SparseSlot, SparseSlot, 12, &physical) != 0 &&
        (speculative || (!UnpackBlock(&physical) && !ReserveBlock(&physical))))
        return false;
    void* const view = MapView(physical, SparseSlot, PROT_READ | PROT_WRITE, SparseSlot);
    if (view == nullptr) {
        (void)sceKernelReleaseDirectMemory(physical, SparseSlot);
        return false;
    }
    // No access to any of it while its units are gathered: a write to one that is mapped would be
    // lost. One reservation over the slot; the units keep their memory, read through the slabs' views.
    const std::uint32_t awake = state.here & ~state.idle;
    if (ReserveOver(reinterpret_cast<void*>(at), SparseSlot, SparseSlot) != 1) std::abort();
    state.idle = state.here;
    UnitsGather(slot, static_cast<std::uint8_t*>(view));
    UnmapView(view, SparseSlot);
    if (!MapSlot(at, PROT_READ | PROT_WRITE, physical)) {
        // The slot stays in units; those that were mapped are mapped again.
        (void)sceKernelReleaseDirectMemory(physical, SparseSlot);
        for (std::size_t unit = 0; unit < SwapUnits; ++unit)
            if (awake >> unit & 1) {
                if (!MapUnit(at + unit * SwapUnit, PROT_READ | PROT_WRITE, UnitPhysical(swap_units[slot * SwapUnits + unit] & UnitIndex)))
                    std::abort();
                state.idle &= ~(1u << unit);
            }
        return false;
    }
    UnitForget(slot);
    range.physical[slot] = physical;
    NoteTouched(slot);
    guest_committed.fetch_add(SparseSlot, std::memory_order_relaxed);
    unpacks.fetch_add(1, std::memory_order_relaxed);
    unit_whole.fetch_add(1, std::memory_order_relaxed);
    *to = SlotOwn;
    return true;
}
#endif

// ---- (EglantinePS5) Prefetch: slots with units in the swap store, brought back on threads of their own ----
// (EDEN_SWAP_PREFETCH, default 1; 0: off. EDEN_SWAP_PREFETCH_THREADS, 2, at most 4.) A fault brings its slot back on the thread
// that touched it, one slot at a time: the replay thread's new-texture path met 439 faults in run B2's 5 s frame, texture after
// texture. Slots asked for ahead are brought back here instead, several at once, while the thread that will read them is still
// at something else: those of the textures the renderer's look-ahead queues and of its larger new textures
// (eden_guest_prefetch), and the EDEN_SWAP_PREFETCH_NEXT (2) slots after one that a renderer thread's fault read back from the
// store (EDEN_SWAP_PREFETCH_NEXT_ALL=1: after any thread's). Only slots in units with a unit in the store: one whose units are all
// in memory comes back at its fault in well under a millisecond. Only into a block the pool has (UnpackUnits' `speculative`:
// never the blocks kept for unpacking, nor the guest's reserve), not while the pool has less than EDEN_SWAP_PREFETCH_FLOOR_MIB
// (96) free in 2 MiB pieces (the keeper's count), and a slot another thread holds is left to it. The queue is lock-free: a fault
// handler queues too.
[[maybe_unused]] bool PrefetchOn() noexcept {
    static const bool on = EnvOr("EDEN_SWAP_PREFETCH", 1) != 0;
    return on;
}
constexpr std::size_t PrefetchCells = 1024; // (a power of two)
struct PrefetchCell {
    std::atomic<std::uint64_t> seq;
    std::uint32_t slot;
};
PrefetchCell prefetch_cells[PrefetchCells];
std::atomic<std::uint64_t> prefetch_enq{0}, prefetch_deq{0};
std::atomic<bool> prefetch_ready{false};
std::size_t prefetch_next = 0;      // (set before prefetch_ready) slots after a fault's to queue
std::size_t burst_floor = 0;        // (EDEN_CRAM_BURST_AHEAD; 0: off)
std::size_t next_ahead = 0;         // (EDEN_CRAM_NEXT_AHEAD) whole slots after a burst's
bool prefetch_next_all = false;     // after any thread's fault, not only a renderer thread's
std::atomic<std::uint64_t> prefetch_queued_n{0}, prefetch_full{0}, prefetch_done{0}, prefetch_units{0}, prefetch_ns{0},
    prefetch_no_store{0}, prefetch_no_memory{0}, prefetch_busy{0}, prefetch_last_push_ns{0};
[[maybe_unused]] void PrefetchInit() noexcept { // (no prefetch thread runs, nothing is queued: prefetch_ready is false)
    for (std::size_t i = 0; i < PrefetchCells; ++i) prefetch_cells[i].seq.store(i, std::memory_order_relaxed);
    prefetch_enq.store(0, std::memory_order_relaxed);
    prefetch_deq.store(0, std::memory_order_relaxed);
    prefetch_next = std::min<std::size_t>(EnvOr("EDEN_SWAP_PREFETCH_NEXT", 2), 8);
    prefetch_next_all = EnvOr("EDEN_SWAP_PREFETCH_NEXT_ALL", 0) != 0;
    burst_floor = EnvOr("EDEN_CRAM_BURST_AHEAD", 1) != 0 ? EnvOr("EDEN_CRAM_BURST_FLOOR_MIB", 1536) << 20 : 0;
    next_ahead = burst_floor != 0 ? std::min<std::size_t>(EnvOr("EDEN_CRAM_NEXT_AHEAD", 0), 4) : 0;
}
// (A bounded queue of many producers and consumers, after Dmitry Vyukov's: each cell's sequence says whose turn it is.)
bool PrefetchPush(std::uint32_t slot) noexcept {
    std::uint64_t at = prefetch_enq.load(std::memory_order_relaxed);
    for (;;) {
        PrefetchCell& cell = prefetch_cells[at & (PrefetchCells - 1)];
        const std::uint64_t seq = cell.seq.load(std::memory_order_acquire);
        const auto diff = static_cast<std::int64_t>(seq) - static_cast<std::int64_t>(at);
        if (diff == 0) {
            if (prefetch_enq.compare_exchange_weak(at, at + 1, std::memory_order_relaxed)) {
                cell.slot = slot;
                cell.seq.store(at + 1, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            return false; // full
        } else {
            at = prefetch_enq.load(std::memory_order_relaxed);
        }
    }
}
[[maybe_unused]] bool PrefetchPop(std::uint32_t* slot) noexcept {
    std::uint64_t at = prefetch_deq.load(std::memory_order_relaxed);
    for (;;) {
        PrefetchCell& cell = prefetch_cells[at & (PrefetchCells - 1)];
        const std::uint64_t seq = cell.seq.load(std::memory_order_acquire);
        const auto diff = static_cast<std::int64_t>(seq) - static_cast<std::int64_t>(at + 1);
        if (diff == 0) {
            if (prefetch_deq.compare_exchange_weak(at, at + 1, std::memory_order_relaxed)) {
                *slot = cell.slot;
                cell.seq.store(at + PrefetchCells, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            return false; // empty
        } else {
            at = prefetch_deq.load(std::memory_order_relaxed);
        }
    }
}
// A slot in units with a unit in a store (a hint, without the lock: looked at again under it).
bool SlotNeedsStore(SparseRange& range, std::size_t slot) noexcept {
    const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table == nullptr || swap_units == nullptr || unit_slots == nullptr || slot >= swap_ref_slots) return false;
    if (SlotState(range, slot) != SlotPacked || !table[slot].units) return false;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit)
        if (StoreRecord(swap_units[slot * SwapUnits + unit])) return true;
    return false;
}
// The slot goes to the prefetch threads: false when it is none to fetch, is queued already, or the queue is full.
bool PrefetchQueueSlot(SparseRange& range, std::size_t slot) noexcept {
    if (!prefetch_ready.load(std::memory_order_acquire) || &range != service_range.load(std::memory_order_acquire)) return false;
    const SlotTables* const tables = slot_tables.load(std::memory_order_acquire);
    if (tables == nullptr || slot >= tables->slots || !SlotNeedsStore(range, slot)) return false;
    if (tables->queued[slot].exchange(1, std::memory_order_acq_rel) != 0) return false;
    if (!PrefetchPush(static_cast<std::uint32_t>(slot))) {
        tables->queued[slot].store(0, std::memory_order_relaxed);
        prefetch_full.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    prefetch_queued_n.fetch_add(1, std::memory_order_relaxed);
    prefetch_last_push_ns.store(SwapNow(), std::memory_order_relaxed);
    return true;
}
// (EglantinePS5) EDEN_CRAM_BURST_AHEAD (default 1; 0 = as before): when units of pinned slots come back in a burst (16 or more by faults within 50 ms: an area's
// load), the rest of each such slot comes back on the prefetch threads, unit by unit, while the thread that faulted goes on: an adventure game
// took 3,700 faults of 100-170 us each on its cores from 195 to 199 s (run 417a), with 3.8 GiB free. Only while the pool is not known to have less than
// EDEN_CRAM_BURST_FLOOR_MIB (1536): what is not used is packed again a minute later. A fault handler: nothing allocated, no environment read.
constexpr std::uint32_t PrefetchPinned = 0x80000000u; // (in the queue) the units of a pinned slot
std::atomic<std::uint64_t> burst_began_ns{0}, burst_slots{0};
std::atomic<unsigned> burst_units{0};
bool PoolSeenUnder(std::size_t bytes) noexcept; // below
[[maybe_unused]] void PinnedUnitCameBack(SparseRange& range, std::size_t slot) noexcept {
    if (burst_floor == 0 || !prefetch_ready.load(std::memory_order_acquire) || &range != service_range.load(std::memory_order_acquire)) return;
    const std::uint64_t now = SwapNow();
    if (now - burst_began_ns.load(std::memory_order_relaxed) > 50'000'000ull) {
        burst_began_ns.store(now, std::memory_order_relaxed);
        burst_units.store(0, std::memory_order_relaxed);
    }
    if (burst_units.fetch_add(1, std::memory_order_relaxed) < 16 || PoolSeenUnder(burst_floor)) return;
    const SlotTables* const tables = slot_tables.load(std::memory_order_acquire);
    if (tables == nullptr || slot >= tables->slots || tables->queued[slot].exchange(1, std::memory_order_acq_rel) != 0) return;
    if (!PrefetchPush(static_cast<std::uint32_t>(slot) | PrefetchPinned)) {
        tables->queued[slot].store(0, std::memory_order_relaxed);
        return;
    }
    burst_slots.fetch_add(1, std::memory_order_relaxed);
    prefetch_last_push_ns.store(now, std::memory_order_relaxed);
}
// (EglantinePS5) EDEN_CRAM_NEXT_AHEAD (default 0: off, as before; 1 to 4: how many): the same for whole slots. When 8 or more packed slots
// came back by faults within 50 ms, the next slots after each are brought back on the prefetch threads. A scene's load fills or reads large areas
// from their start on: at 196 s of run 475 an adventure game's cores met 250 such slots within 0.6 s, 1 ms each, one fault after another
// (281 ms in the handler, and 127 ms of waits behind it), in pauses of 292 and 300 ms. Memory: only what the pool has free above
// EDEN_CRAM_BURST_FLOOR_MIB; a slot nobody wanted is packed again as any idle one. Line: EDEN_CRAM_AHEAD, next_slots.
constexpr std::uint32_t PrefetchWhole = 0x40000000u; // (in the queue) a slot to bring back whole
std::atomic<std::uint64_t> cold_began_ns{0}, next_slots{0}, next_back{0};
std::atomic<unsigned> cold_slots{0};
[[maybe_unused]] void ColdSlotCameBack(SparseRange& range, std::size_t slot) noexcept { // (a fault handler, no lock held)
    if (next_ahead == 0 || !prefetch_ready.load(std::memory_order_acquire) || &range != service_range.load(std::memory_order_acquire)) return;
    const std::uint64_t now = SwapNow();
    if (now - cold_began_ns.load(std::memory_order_relaxed) > 50'000'000ull) {
        cold_began_ns.store(now, std::memory_order_relaxed);
        cold_slots.store(0, std::memory_order_relaxed);
    }
    if (cold_slots.fetch_add(1, std::memory_order_relaxed) < 8 || PoolSeenUnder(burst_floor)) return;
    const SlotTables* const tables = slot_tables.load(std::memory_order_acquire);
    if (tables == nullptr) return;
    for (std::size_t next = slot + 1; next <= slot + next_ahead && next < tables->slots; ++next) {
        if (SlotState(range, next) != SlotPacked) continue; // (a hint: PrefetchWholeSlot looks again under the lock)
        if (tables->queued[next].exchange(1, std::memory_order_acq_rel) != 0) continue;
        if (!PrefetchPush(static_cast<std::uint32_t>(next) | PrefetchWhole)) {
            tables->queued[next].store(0, std::memory_order_relaxed);
            return;
        }
        next_slots.fetch_add(1, std::memory_order_relaxed);
        prefetch_last_push_ns.store(now, std::memory_order_relaxed);
    }
}
// A fault read its slot back from the store (a fault handler): the slots after it are queued.
void PrefetchAfterFault(SparseRange& range, std::size_t slot) noexcept {
    if (prefetch_next == 0 || !prefetch_ready.load(std::memory_order_acquire)) return;
    if (!prefetch_next_all && SwapThreadClass() != WaitRenderer) return;
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    for (std::size_t next = slot + 1; next <= slot + prefetch_next && next < slots; ++next) (void)PrefetchQueueSlot(range, next);
}

