// SPDX-License-Identifier: GPL-3.0-or-later
// pack_units.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// A slot packed: in units (PackSlotUnits) or whole (PackSlot); the slabs' and the store's upkeep (UnitsEvict, SlabCompact, UnitSweep).
// Owns: the scratch buffers of a pack. Lock: pack_mutex held by the caller; each slot's lock is tried, never waited for.
// Called by: the scanner's pass (passes.inc) and requests for memory (recover.inc).

#ifdef PS5_NATIVE
// ---- Units: how a slot goes in units, and what becomes of its units afterwards (see "Units" above) ----
std::size_t ProbeColdSeconds() noexcept;
std::uint8_t* unit_scratch = nullptr; // a slot's packed units, side by side (pack_mutex)
std::uint8_t* unit_stage = nullptr;   // idle units' bytes at their places in a slot (pack_mutex)
bool UnitsReady() noexcept {
    return unit_zstd_ready.load(std::memory_order_acquire) && unit_slots != nullptr && unit_bytes != nullptr &&
           unit_poor != nullptr && swap_units != nullptr && unit_scratch != nullptr && unit_stage != nullptr &&
           slab_base != 0 && IdleEnabled() && idle_since != nullptr && !PackKeep();
}

// Idle -> Packed, in units (the slot is locked and Idle; pack_mutex held).
// `raw` (EDEN_CRAM_PIN_UNITS=3, ColdToUnits): all of it as it is, into free units of the slabs there are, so that its block goes back.
bool PackSlotUnits(SparseRange& range, std::size_t slot, Swap swap, bool raw = false) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    const std::uintptr_t at = SlotAddress(range, slot);
    const SwapWrites writes = swap == Swap::Urgent ? SwapWrites::Urgent : swap == Swap::Yes ? SwapWrites::Budget : SwapWrites::None;
    if (!raw && writes == SwapWrites::None && unit_poor[slot] != 0) {
        UnlockSlot(range, slot, SlotIdle);
        pack_skips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Readable, not writable, while its units are looked at.
    if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_READ) != 0) std::abort();
    std::uint32_t taken[SwapUnits] = {};
    std::uint32_t got = 0;
    const auto leave = [&]() noexcept {
        for (std::size_t unit = 0; unit < SwapUnits; ++unit)
            if (got >> unit & 1) (void)UnitGive(taken[unit]);
        if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_NONE) != 0) std::abort();
        UnlockSlot(range, slot, SlotIdle);
        pack_skips.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    std::uint32_t units[SwapUnits] = {};
    std::uint16_t sizes[SwapUnits] = {};
    bool wrote = false;
    std::size_t used = 0;
    const std::uint64_t unread = swap_unread;
    if (!raw) {
        const SlotIoScope io{slot, 1, SwapOn()}; // (EglantinePS5: what a fault waiting for this slot waits for)
        used = UnitsOut(reinterpret_cast<const std::uint8_t*>(at), 0xFFFFFFFFu, units, sizes, unit_scratch, 0, writes, &wrote);
    }
    if (!raw && swap_send_apart && swap_sent) return leave(); // (EDEN_PACK_APART: whole, until the store has all of it)
    std::uint32_t stay = 0;
    std::size_t packed_units = 0;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        if (units[unit] == 0) stay |= 1u << unit;
        else if (units[unit] != UnitZero && (units[unit] & UnitPacked)) ++packed_units;
    }
    const std::size_t staying = static_cast<std::size_t>(__builtin_popcount(stay));
    if (!raw && stay != 0 && SparseSlot - staying * SwapUnit - used < UnitMinGain) {
        if (writes == SwapWrites::None && swap_unread == unread) unit_poor[slot] = 1;
        return leave();
    }
    // Memory of their own for the units that stay.
    const std::size_t slabs_before = slab_held.load(std::memory_order_relaxed);
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        if (!(stay >> unit & 1)) continue;
        if (!UnitTake(&taken[unit], raw ? UnitSlabs - 1 : UnitSlabs)) return leave(); // (raw: no new slab)
        got |= 1u << unit;
        std::memcpy(UnitView(taken[unit]), reinterpret_cast<const void*>(at + unit * SwapUnit), SwapUnit);
    }
    if (used != 0 && !StoreStart()) return leave();
    DropSlotAliases(range, slot);
    // The slot's address space is a reservation from here: every access faults and waits for the slot.
    const int reserved = ReserveOver(reinterpret_cast<void*>(at), SparseSlot, SparseSlot);
    if (reserved == -1) return leave();
    if (reserved != 1) std::abort(); // unmapped and not reserved: another mapping could land in the guest's range
    std::int64_t donate = range.physical[slot];
    void* data = nullptr;
    if (used != 0) {
        data = StoreAlloc(used, &donate);
        if (data == nullptr) {
            // No room in the packed store: the block, untouched, comes back.
            if (!MapSlot(at, PROT_NONE, range.physical[slot])) std::abort();
            for (std::size_t unit = 0; unit < SwapUnits; ++unit)
                if (got >> unit & 1) (void)UnitGive(taken[unit]);
            UnlockSlot(range, slot, SlotIdle);
            pack_skips.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::memcpy(data, unit_scratch, used);
    }
    pack_released = false;
    if (donate >= 0 && packing_for_keeper && KeepForFrame(donate)) { // (EDEN_POOL_FRAME_MIB)
        pack_released = slab_held.load(std::memory_order_relaxed) <= slabs_before;
    } else if (donate >= 0 && (recovering || !KeepForUnpack(donate))) {
        if (sceKernelReleaseDirectMemory(donate, SparseSlot) != 0) std::abort();
        // (Not counted as given back when the units that stay took a new slab.)
        pack_released = slab_held.load(std::memory_order_relaxed) <= slabs_before;
    }
    range.physical[slot] = -1;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        const bool stays = (stay >> unit & 1) != 0;
        swap_units[slot * SwapUnits + unit] = stays ? UnitHere | taken[unit] : units[unit];
        unit_bytes[slot * SwapUnits + unit] = stays ? std::uint16_t{0} : sizes[unit];
        if (stays) slab_owner[taken[unit]] = static_cast<std::uint32_t>(slot * SwapUnits + unit + 1);
    }
    unit_slots[slot] = {stay, stay, idle_since[slot], 0};
    table[slot] = {data, static_cast<std::uint32_t>(used), 0, 0, true};
    guest_committed.fetch_sub(SparseSlot - staying * SwapUnit, std::memory_order_relaxed);
    packed_count.fetch_add(1, std::memory_order_relaxed);
    packed_bytes.fetch_add(used, std::memory_order_relaxed);
    packs.fetch_add(1, std::memory_order_relaxed);
    unit_slots_made.fetch_add(1, std::memory_order_relaxed);
    unit_packed.fetch_add(packed_units, std::memory_order_relaxed);
    unit_stayed.fetch_add(staying, std::memory_order_relaxed);
    if (wrote && slot < cold_since.size()) NoteSwapWrite(slot, ColdNow() - cold_since[slot], true);
    UnlockSlot(range, slot, SlotPacked);
    return true;
}

// The idle units of a slot in units go the way its others went (the slot is locked; pack_mutex
// held). Returns how many went; *blocks: slabs that went back to the pool with them. *wont: those that do not pack.
// (EglantinePS5, EDEN_CRAM_PIN_PARTS) `ahead`: what UnitsOut made of the units in ahead->mask before the slot was locked, from their bytes in unit_stage,
// with what it packed at the start of unit_scratch. A unit whose bytes are others by now stays.
struct UnitsAhead {
    std::uint32_t mask = 0;
    std::size_t used = 0;
    std::uint32_t units[SwapUnits]{};
    std::uint16_t sizes[SwapUnits]{};
};
std::size_t UnitsEvict(std::size_t slot, SwapWrites writes, std::size_t* blocks, std::uint32_t* wont = nullptr, const UnitsAhead* ahead = nullptr) noexcept {
    const AssetSend asset_send{slot};
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    UnitSlot& state = unit_slots[slot];
    const std::uint32_t mask = state.idle & state.here;
    if (mask == 0) return 0;
    std::uint32_t* const records = swap_units + slot * SwapUnits;
    std::uint16_t* const bytes = unit_bytes + slot * SwapUnits;
    // The slot's packed piece is made anew: the units it still holds first, then those that join them.
    std::uint32_t moved[SwapUnits];
    std::size_t used = ahead != nullptr ? ahead->used : 0, dead = 0;
    const auto* const old = static_cast<const std::uint8_t*>(table[slot].data);
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        moved[unit] = records[unit];
        if ((state.here >> unit & 1) || records[unit] == UnitZero || !(records[unit] & UnitPacked)) continue;
        if (old == nullptr) return 0; // (never: a packed unit has its piece)
        std::memcpy(unit_scratch + used, old + (records[unit] & UnitIndex), bytes[unit]);
        moved[unit] = UnitPacked | static_cast<std::uint32_t>(used);
        used += bytes[unit];
    }
    for (std::size_t unit = 0; unit < SwapUnits && ahead == nullptr; ++unit)
        if (mask >> unit & 1) std::memcpy(unit_stage + unit * SwapUnit, UnitView(records[unit] & UnitIndex), SwapUnit);
    std::uint32_t units[SwapUnits];
    std::uint16_t sizes[SwapUnits];
    bool wrote = false;
    const std::uint64_t unread = swap_unread;
    if (ahead != nullptr) {
        for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
            units[unit] = 0, sizes[unit] = 0;
            const bool same = (mask & ahead->mask) >> unit & 1 &&
                              std::memcmp(unit_stage + unit * SwapUnit, UnitView(records[unit] & UnitIndex), SwapUnit) == 0;
            if (same) units[unit] = ahead->units[unit], sizes[unit] = ahead->sizes[unit];
            else if (ahead->mask >> unit & 1) dead += ahead->sizes[unit]; // (its packed bytes are of no use)
        }
    } else {
        const SlotIoScope io{slot, 1, SwapOn()}; // (EglantinePS5: what a fault waiting for this slot waits for)
        used = UnitsOut(unit_stage, mask, units, sizes, unit_scratch, used, writes, &wrote);
    }
    std::uint32_t going = 0;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit)
        if ((mask >> unit & 1) && units[unit] != 0) going |= 1u << unit;
    if (wont != nullptr) *wont = mask & ~going;
    if (going == 0) {
        if (ahead == nullptr && writes == SwapWrites::None && swap_unread == unread) unit_poor[slot] = 1;
        return 0;
    }
    void* fresh = nullptr;
    bool anew = true;
    if (used != 0) {
        if (StoreStart()) fresh = StoreAlloc(used, nullptr);
        if (fresh != nullptr) {
            std::memcpy(fresh, unit_scratch, used);
        } else {
            // The pool has no block for the packed store now (this runs when memory is short). The
            // old piece stays as it is, the units that were to join it stay in memory, and those
            // that are zeroes or in the swap store go: what was appended for them is not lost.
            anew = false;
            for (std::size_t unit = 0; unit < SwapUnits; ++unit)
                if ((going >> unit & 1) && units[unit] != UnitZero && (units[unit] & UnitPacked)) going &= ~(1u << unit);
            if (going == 0) return 0;
        }
    }
    if (anew) {
        if (table[slot].data != nullptr) {
            packed_bytes.fetch_sub(table[slot].size, std::memory_order_relaxed);
            StoreRelease(table[slot].data, table[slot].size);
        }
        packed_bytes.fetch_add(used, std::memory_order_relaxed);
        table[slot].data = fresh;
        table[slot].size = static_cast<std::uint32_t>(used);
        state.dead = static_cast<std::uint32_t>(dead);
    }
    std::size_t gone = 0;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        if (going >> unit & 1) {
            const std::uint32_t index = records[unit] & UnitIndex;
            records[unit] = units[unit];
            bytes[unit] = sizes[unit];
            if (UnitGive(index) && blocks != nullptr) ++*blocks;
            ++gone;
        } else if (anew && !(state.here >> unit & 1)) {
            records[unit] = moved[unit];
        }
    }
    state.here &= ~going;
    state.idle &= ~going;
    guest_committed.fetch_sub(gone * SwapUnit, std::memory_order_relaxed);
    unit_evicted.fetch_add(gone, std::memory_order_relaxed);
    return gone;
}

// Idle units move out of the slabs that hold few, from the last slab down into room before it, so
// that those slabs go back to the pool (pack_mutex held). A unit that is mapped stays where it is.
void SlabCompact(SparseRange& range) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table == nullptr || slab_base == 0) return;
    std::size_t moves = 0;
    for (std::size_t slab = UnitSlabs; slab-- > 0 && moves < 512;) {
        Spin(slab_lock);
        const std::uint32_t used = slab_physical[slab] >= 0 ? slab_used[slab] : 0;
        slab_lock.clear(std::memory_order_release);
        if (used == 0 || __builtin_popcount(used) > 8) continue;
        for (std::size_t bit = 0; bit < SwapUnits; ++bit) {
            if (!(used >> bit & 1)) continue;
            const std::uint32_t index = static_cast<std::uint32_t>(slab * SwapUnits + bit);
            const std::uint32_t owner = slab_owner[index]; // (looked at again under the slot's lock)
            if (owner == 0) continue;
            const std::size_t slot = (owner - 1) / SwapUnits, unit = (owner - 1) % SwapUnits;
            if (!TryLockSlot(range, slot)) continue;
            const std::uint8_t slot_state = SlotState(range, slot);
            bool room = true;
            if (slot_state == SlotPacked && table[slot].units && (unit_slots[slot].here >> unit & 1) &&
                (unit_slots[slot].idle >> unit & 1) && swap_units[slot * SwapUnits + unit] == (UnitHere | index)) {
                std::uint32_t fresh = 0;
                room = UnitTake(&fresh, slab);
                if (room) {
                    std::memcpy(UnitView(fresh), UnitView(index), SwapUnit);
                    swap_units[slot * SwapUnits + unit] = UnitHere | fresh;
                    slab_owner[fresh] = owner;
                    (void)UnitGive(index);
                    ++moves;
                }
            }
            UnlockSlot(range, slot, slot_state);
            if (!room) {
                unit_moved.fetch_add(moves, std::memory_order_relaxed);
                return; // no slab before this one has room
            }
        }
    }
    unit_moved.fetch_add(moves, std::memory_order_relaxed);
}

// Each slot in units, once a pass or at a request for memory (pack_mutex held): units still idle
// after `idle_for` seconds go; and, for the pass (`cool`), the units of a slot left alone for its
// time lose their access, in one reservation over the slot. Stops once `want` bytes of slabs went
// back (0: no such end). Returns the bytes of slabs that went back to the pool.
// (EglantinePS5, EDEN_SWAP_GPU_KEEP) With writes, slots stamped as the renderer's storage (GpuSourceRecent) give only what costs
// no write in a first round (zstd units into the packed store, units the store holds), and their other idle units go in a second
// round, if the first did not give `want` (with 2, never for the keeper's writes). The keeper's sweep stops for a request that
// waits for pack_mutex (EDEN_SWAP_READS_FIRST), as its round of slots does (RecoverMemory).
std::size_t UnitSweep(SparseRange& range, std::uint32_t now, std::size_t idle_for, bool cool, SwapWrites writes,
                      std::size_t want) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table == nullptr || !UnitsReady()) return 0;
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    const std::size_t before = slab_held.load(std::memory_order_relaxed);
    const std::size_t store_before = store_held.load(std::memory_order_relaxed);
    std::size_t evicted = 0, blocks = 0;
    const unsigned gpu_mode = writes != SwapWrites::None ? GpuKeepMode() : 0;
    const bool yields = writes == SwapWrites::Budget && ReadsFirstOn();
    for (int round = 0; round < (gpu_mode != 0 ? 2 : 1); ++round) { // (the loop over the slots below is its body)
    if (round == 1 && (swap_refused || (want != 0 && blocks * SparseSlot >= want) ||
                       (gpu_mode >= 2 && writes == SwapWrites::Budget) || (yields && pack_waiters.load(std::memory_order_acquire) != 0)))
        break;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        if (yields && pack_waiters.load(std::memory_order_acquire) != 0) break; // (a request waits for the lock)
        if (pack_gives_way && pack_draw_waiters.load(std::memory_order_acquire) != 0) break; // (EDEN_PACK_APART: RecoverMemory goes on after it)
        if (cool && PackApartOn()) PackYield(); // (the scanner's pass, no slot's lock held)
        if (RecoverTimeUp()) break; // (EglantinePS5, EDEN_RECOVER_MS)
        if (SlotState(range, slot) != SlotPacked || !table[slot].units) continue;
        // (Round 0: every slot, a renderer's one evicted without writes; round 1: those, with writes, and nothing else.)
        const bool gpu = gpu_mode != 0 && GpuSourceRecent(slot, now);
        if (round == 1 && !gpu) continue;
        const SwapWrites slot_writes = gpu && round == 0 ? SwapWrites::None : writes;
        const bool may_cool = cool && round == 0;
        const UnitSlot peek = unit_slots[slot]; // (looked at again under the slot's lock)
        const bool due = peek.idle != 0 && now - peek.idle_since >= idle_for &&
                         !(slot_writes == SwapWrites::None && unit_poor[slot] != 0) &&
                         // (ColdToUnits: its block went back already; a write would free units among those in use, not a block)
                         !(PinLevel() >= 3 && slot_writes != SwapWrites::None && peek.here == 0xFFFFFFFFu);
        const bool cools = may_cool && (peek.here & ~peek.idle) != 0 &&
                           now - touch_since[slot].load(std::memory_order_relaxed) >=
                               (IdleBackoff() << std::min<unsigned>(touch_times[slot].load(std::memory_order_relaxed), 3));
        if (!due && !cools) continue;
        if (!TryLockSlot(range, slot)) continue;
        // (Another thread may have made it whole, or given it back, between the look and the lock.)
        const std::uint8_t found = SlotState(range, slot);
        if (found == SlotPacked && table[slot].units) {
            UnitSlot& state = unit_slots[slot];
            if (state.idle != 0 && now - state.idle_since >= idle_for && !(slot_writes == SwapWrites::None && unit_poor[slot] != 0)) {
                const std::uint64_t written = swap_written.load(std::memory_order_relaxed);
                evicted += UnitsEvict(slot, slot_writes, &blocks);
                if (gpu) (round == 0 ? gpu_passed_over : swap_written.load(std::memory_order_relaxed) != written ? gpu_taken : gpu_passed_over)
                             .fetch_add(1, std::memory_order_relaxed);
            } else if (may_cool && (state.here & ~state.idle) != 0 && !GpuKeepsSlot(slot)) {
                // (EglantinePS5: a slot mapped for the GPU keeps the units it has back, GpuKeepsSlot.)
                // Not while they are written: the sampled hash of the units with access must have
                // stood still for ProbeColdSeconds, as a slot's must (ProbeSlot has why).
                const std::uint32_t awake = state.here & ~state.idle;
                std::uint64_t hash = awake;
                for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
                    if (!(awake >> unit & 1)) continue;
                    const auto* const word =
                        reinterpret_cast<const volatile std::uint64_t*>(UnitView(swap_units[slot * SwapUnits + unit] & UnitIndex));
                    for (std::size_t i = 0; i < SwapUnit / 8; i += SwapUnit / 8 / 16) hash = Mix(hash, word[i] ^ word[i + 1]);
                }
                if (slot >= cold_hash.size() || slot >= cold_since.size()) {
                    // (no place to keep the hash: left as it is)
                } else if (cold_hash[slot] != hash) {
                    cold_hash[slot] = hash;
                    cold_since[slot] = now;
                } else if (now - cold_since[slot] >= ProbeColdSeconds()) {
                    const int reserved = ReserveOver(reinterpret_cast<void*>(SlotAddress(range, slot)), SparseSlot, SparseSlot);
                    if (reserved == 0) std::abort(); // unmapped and not reserved
                    if (reserved == 1) {
                        // (Units idle since before keep their time: they go when theirs is up.)
                        if (state.idle == 0) state.idle_since = now;
                        state.idle = state.here;
                        idled.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
        UnlockSlot(range, slot, found);
        if (swap_refused && writes != SwapWrites::None) break;
        if (want != 0 && blocks * SparseSlot >= want) break;
    }
    } // (the rounds)
    if (evicted != 0) SlabCompact(range);
    // Less what the packed store took for the units that went into it.
    const std::size_t after = slab_held.load(std::memory_order_relaxed) + store_held.load(std::memory_order_relaxed);
    return before + store_before > after ? before + store_before - after : 0;
}
#endif

// Idle -> Packed (Own, without Idle slots): the scanner, or a recovery (pack_mutex held). Readable
// and not writable while it is compressed, then the zero block with no access.
bool PackSlot(SparseRange& range, std::size_t slot, Swap swap = Swap::No) noexcept {
#ifdef PS5_NATIVE
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table == nullptr) return false;
    if (GpuKeepsSlot(slot)) {
        pack_gpu_skips.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // (EglantinePS5, EDEN_SWAP_GPU_KEEP=2: storage the renderer reads soon is not written by the keeper; packed in memory still)
    if (swap == Swap::Yes && GpuKeepMode() >= 2 && GpuSourceRecent(slot, ColdNow())) {
        swap = Swap::Reuse;
        gpu_passed_over.fetch_add(1, std::memory_order_relaxed);
    }
    if (!TryLockSlot(range, slot)) return false;
    const AssetSend asset_send{slot};
    // Only a slot that is still what it was chosen for: Idle, where slots are made Idle (one touched
    // since its caller listed it is in use again: Own or Clean), else Own. (And not mapped for the
    // GPU since: GpuKeepsSlot.)
    const std::uint8_t before = SlotState(range, slot);
    if (before != (IdleEnabled() && idle_since != nullptr ? SlotIdle : SlotOwn) || GpuKeepsSlot(slot)) {
        UnlockSlot(range, slot, before);
        return false;
    }
    const std::uintptr_t at = SlotAddress(range, slot);
    const int access_before = before == SlotOwn ? PROT_READ | PROT_WRITE : PROT_NONE;
    // The slot stays as it was.
    const auto leave = [&](bool skipped) noexcept {
        if (mprotect(reinterpret_cast<void*>(at), SparseSlot, access_before) != 0) std::abort();
        UnlockSlot(range, slot, before);
        if (skipped) pack_skips.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const bool in_swap = table[slot].swap != 0; // Idle from Clean: the swap store has its bytes, and where is known
    // In units, when they are on (a slot with a whole copy in the swap store goes as it always did).
    if (!in_swap && before == SlotIdle && UnitsReady()) return PackSlotUnits(range, slot, swap);
    if (in_swap && swap == Swap::No) {
        UnlockSlot(range, slot, before);
        return false;
    }
    int size = 0;
    void* data = nullptr;
    bool to_swap = in_swap;
    std::uint64_t hash = 0;
    std::uint32_t units[SwapUnits];
    if (!in_swap) {
        const bool may_swap = swap != Swap::No && SwapOn() && swap_units != nullptr;
        // Known not to compress: nothing to do unless it may go to the swap store; and one that is to
        // go without a write is not looked up again while it is as it was when the store had not all
        // of it (swap_absent).
        bool compresses = false;
        if (pack_raw != nullptr && pack_raw[slot] != 0) {
            if (!may_swap || (swap == Swap::Reuse && swap_absent != nullptr && swap_absent[slot] != 0)) {
                UnlockSlot(range, slot, before);
                pack_skips.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        // Readable, not writable, while it is compressed (or looked up in the swap store and written there).
        if (before == SlotOwn) Fence(at);
        else if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_READ) != 0) std::abort();
        if (pack_raw == nullptr || pack_raw[slot] == 0) {
            size = LZ4_compress_default(reinterpret_cast<const char*>(at), pack_scratch.data(),
                                        static_cast<int>(SparseSlot), static_cast<int>(pack_scratch.size()));
            compresses = size > 0 && size <= static_cast<int>(SparseSlot * PackMaxRatio);
            if (pack_raw != nullptr) pack_raw[slot] = compresses ? 0 : 1;
        }
        if (!compresses) {
            // Not for the packed store. To the swap store when it may, while the slot can still be read.
            if (!may_swap) return leave(true);
            const std::uint64_t written = swap_written.load(std::memory_order_relaxed);
            const SwapWrites writes =
                swap == Swap::Reuse ? SwapWrites::None : swap == Swap::Urgent ? SwapWrites::Urgent : SwapWrites::Budget;
            const SlotIoScope io{slot, 1}; // (EglantinePS5: what a fault waiting for this slot waits for)
            const std::uint64_t unread = swap_unread;
            if (!SwapOutSlot(at, units, writes)) {
                if (swap == Swap::Reuse && swap_absent != nullptr && swap_unread == unread) swap_absent[slot] = 1;
                return leave(true);
            }
            hash = FullHash(at, SparseSlot);
            if (slot < cold_since.size())
                NoteSwapWrite(slot, ColdNow() - cold_since[slot], swap_written.load(std::memory_order_relaxed) != written);
            to_swap = true;
        } else if (!StoreStart()) {
            return leave(true);
        }
    }
    DropSlotAliases(range, slot);
    // No access first: from here every reader faults and waits for the slot. Mapped readable even
    // for a moment, the zero block would show zeroes where the guest's data was (a pointer read
    // there made a guest thread jump to address 0).
    if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_NONE) != 0) std::abort();
    if (!MapSlot(at, PROT_NONE, zero_block)) {
        // The system will not map with no access: the slot stays as it was, and packing stops.
        // (What went to the swap store for it stays there: found again by its contents.)
        pack_refused.store(true, std::memory_order_relaxed);
        Note("EDEN_CRAM_PACK off: the system refused a no-access mapping\n");
        return leave(false);
    }
    // The slot's block, mapped nowhere now: the store may take it when the pool has no block.
    std::int64_t donate = PackKeep() && pack_kept != nullptr ? -1 : range.physical[slot];
    if (!to_swap) {
        data = StoreAlloc(static_cast<std::size_t>(size), &donate);
        if (data == nullptr) {
            // No room anywhere (the store's address space is full): the block, untouched, comes back.
            if (!MapSlot(at, access_before, range.physical[slot])) std::abort();
            UnlockSlot(range, slot, before);
            pack_skips.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::memcpy(data, pack_scratch.data(), static_cast<std::size_t>(size));
    }
    pack_released = false;
    if (PackKeep() && pack_kept != nullptr) {
        pack_kept[slot] = range.physical[slot];
    } else if (donate >= 0 && packing_for_keeper && KeepForFrame(donate)) { // (EDEN_POOL_FRAME_MIB)
        pack_released = true;
    } else if (donate >= 0 && (recovering || !KeepForUnpack(donate))) {
        if (sceKernelReleaseDirectMemory(donate, SparseSlot) != 0) std::abort();
        pack_released = true;
    }
    range.physical[slot] = -1;
    guest_committed.fetch_sub(SparseSlot, std::memory_order_relaxed);
    if (in_swap) {
        swap_reused.fetch_add(1, std::memory_order_relaxed); // its entry stays: nothing was looked up or written
    } else if (to_swap) {
        std::memcpy(swap_units + slot * SwapUnits, units, sizeof(units));
        table[slot] = {nullptr, 0, 1, hash};
        swap_slots.fetch_add(1, std::memory_order_relaxed);
    } else {
        table[slot] = {data, static_cast<std::uint32_t>(size), 0, 0};
        packed_count.fetch_add(1, std::memory_order_relaxed);
        packed_bytes.fetch_add(static_cast<std::uint64_t>(size), std::memory_order_relaxed);
    }
    packs.fetch_add(1, std::memory_order_relaxed);
    UnlockSlot(range, slot, SlotPacked);
    return true;
#else
    (void)range;
    (void)slot;
    (void)swap;
    return false;
#endif
}

