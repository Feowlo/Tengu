// SPDX-License-Identifier: GPL-3.0-or-later
// pins.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Pinned slots, whose memory the GPU has views of: the units no view shows are looked at (PinLook) and give their memory up (PinFree).
// Owns: the look's place and times, the settled slots (EDEN_CRAM_SETTLE_MIB), how plentiful the pool must be to leave units alone (PinPlenty*).
// Lock: each slot's while its units change; pack_mutex where data goes to a store.
// Called by: the scanner's thread, in slices.

// (EglantinePS5, EDEN_CRAM_PIN_CHECK=1) Every 30 s: the units of the pinned slots no view shows are looked at. One that is zero at two
// looks, or whose bytes have been the same for 60 s, is marked (above), if the slot has 4 of them (less would not be worth its mapping in
// pieces: each such slot costs a page table). A quarter of the slots with marks are compared at each look, through a mapping of their own.
// The EDEN_CRAM_PIN_CHECK line, once a minute: what would be free now, and since the start what came back, by what and how soon.
#ifdef PS5_NATIVE
extern "C" [[gnu::weak]] std::int32_t sceKernelQueryMemoryProtection(void*, void**, void**, std::uint32_t*);
#endif
#ifdef PS5_NATIVE
std::atomic<std::uint64_t> pin_given{0}, pin_view_backs{0};
// (EDEN_CRAM_PIN_UNITS) The units in `take` of a pinned slot, seen by no view, give their memory up. Returns the units without memory now.
std::uint32_t PinFree(SparseRange& range, std::size_t slot, std::uint32_t take, PinUnit* units) noexcept {
    if (pack_waiters.load(std::memory_order_acquire) != 0) return 0; // (a request for memory goes first)
    const std::lock_guard pack_lock{pack_mutex};
    holding_pack = true;
    struct Held { ~Held() { holding_pack = false; } } held;
    if (packed_slots.load(std::memory_order_acquire) == nullptr || !UnitsReady()) return 0;
    constexpr int DonateUnits = 4; // (PinLook's PinMinUnits: fewer are not worth making a slot one in units)
    static UnitsAhead ahead; // (pack_mutex)
    const bool parts = PinParts();
    if (parts) {
        // Packed first, from a copy, with the slot as it is: only pack_mutex is held, under which units of a pinned slot go.
        const std::uint8_t seen = SlotState(range, slot);
        if (!SlotPinned(slot) || (seen != SlotOwn && !PinnedUnits(slot, seen))) return 0;
        for (std::uint32_t mask = take; mask != 0; mask &= mask - 1) {
            const auto u = static_cast<std::size_t>(__builtin_ctz(mask));
            std::memcpy(unit_stage + u * SwapUnit, reinterpret_cast<const void*>(SlotAddress(range, slot) + u * SwapUnit), SwapUnit);
        }
        ahead = {};
        bool wrote = false;
        const AssetSend asset_send{slot}; // (as in UnitsEvict)
        ahead.used = UnitsOut(unit_stage, take, ahead.units, ahead.sizes, unit_scratch, 0, SwapWrites::None, &wrote);
        for (std::uint32_t mask = take; mask != 0; mask &= mask - 1) {
            const auto u = static_cast<std::size_t>(__builtin_ctz(mask));
            if (ahead.units[u] != 0) ahead.mask |= 1u << u;
            else if (PinQuiet()) units[u].poor = std::max<std::uint32_t>(ColdNow() + 300, 1); // (its hash is kept)
            else units[u].hash = 0;
        }
        take = ahead.mask;
        if (take == 0 || (seen == SlotOwn && __builtin_popcount(take) < DonateUnits)) {
            pin_ahead_none.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
    }
    if (!TryLockSlotRaw(range, slot)) return 0;
    std::uint8_t state = SlotState(range, slot);
    const bool was_units = PinnedUnits(slot, state);
    for (std::size_t u = 0; u < SwapUnits; ++u)
        if (units[u].shown.load(std::memory_order_relaxed) != 0) take &= ~(1u << u);
    if (!SlotPinned(slot) || take == 0 || !(PinnedUnits(slot, state) || (state == SlotOwn && PinDonate(range, slot)))) {
        UnlockSlot(range, slot, state);
        return 0;
    }
    state = SlotPacked;
    UnitSlot& slot_units = unit_slots[slot];
    take &= slot_units.here & ~slot_units.idle;
    if (parts && take == 0) {
        UnlockSlot(range, slot, state);
        return ~slot_units.here;
    }
    // No access first: what is read then, through the slab's view, is what it will be (no view of the GPU's shows these units).
    const std::uintptr_t at = SlotAddress(range, slot);
    bool whole = !parts || !was_units || slot_units.here == 0xFFFFFFFFu; // (whole: a large mapping is not split, MakeFine)
    if (!whole) {
        DropSlotUnits(range, slot, take);
        for (std::size_t u = 0; u < SwapUnits && !whole;) {
            if (!(take >> u & 1)) {
                ++u;
                continue;
            }
            std::size_t end = u + 1;
            while (end < SwapUnits && (take >> end & 1)) ++end;
            const int reserved = ReserveOver(reinterpret_cast<void*>(at + u * SwapUnit), (end - u) * SwapUnit, FinePage);
            if (reserved == -1) whole = true; // (as it was: the slot goes whole)
            else if (reserved != 1) std::abort();
            u = end;
        }
    }
    if (whole) {
        DropSlotAliases(range, slot);
        if (ReserveOver(reinterpret_cast<void*>(at), SparseSlot, SparseSlot) != 1) std::abort();
    }
    const std::uint32_t unmapped = whole ? 0xFFFFFFFFu : take | slot_units.idle;
    for (std::uint32_t mask = take; mask != 0; mask &= mask - 1) {
        const auto u = static_cast<std::size_t>(__builtin_ctz(mask));
        // (Level 1: one written since the look stays.)
        if (PinLevel() >= 2 || SwapUnitZero(UnitView(swap_units[slot * SwapUnits + u] & UnitIndex))) slot_units.idle |= 1u << u;
    }
    slot_units.idle_since = ColdNow();
    std::uint32_t wont = 0; // (EDEN_CRAM_PIN_QUIET)
    const std::size_t given = slot_units.idle != 0 ? UnitsEvict(slot, SwapWrites::None, nullptr, &wont, parts ? &ahead : nullptr) : 0;
    pin_given.fetch_add(given, std::memory_order_relaxed);
    pin_free_looks.fetch_add(1, std::memory_order_relaxed);
    if (given == 0) pin_free_none.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t u = 0; u < SwapUnits; ++u) { // those that stay
        if (!(slot_units.here >> u & 1)) {
            if (take >> u & 1) units[u].marked = (units[u].marked & ~PinGivenMask) | (std::max<std::uint32_t>(ColdNow(), 1) & PinGivenMask); // (PinNoteBack)
            continue;
        }
        if ((unmapped >> u & 1) != 0 && !MapUnit(at + u * SwapUnit, PROT_READ | PROT_WRITE, UnitPhysical(swap_units[slot * SwapUnits + u] & UnitIndex))) std::abort();
        if (!(take >> u & 1)) continue;
        if (!parts && PinQuiet() && (wont >> u & 1)) units[u].poor = std::max<std::uint32_t>(ColdNow() + 300, 1); // (its hash is kept)
        else units[u].hash = 0;
    }
    slot_units.idle = 0;
    const std::uint32_t away = ~slot_units.here;
    UnlockSlot(range, slot, state);
    return away;
}
// ---- (EglantinePS5) EDEN_CRAM_SETTLE_MIB (default 0: off; needs EDEN_CRAM_PIN_UNITS=2 or 3): settled slots ----
// The slabs of pinned slots cannot go back while a view shows one of their units, so what is free in them is only of use to something that
// has a block of its own now. Run 389c had 430 to 549 MiB free there with nobody to take it: EDEN_CRAM_PIN_UNITS=3 found 300 slots in 20
// minutes, as a slot it moved had to be left alone (a touch made it whole again). A settled slot has a pin of its own: its bytes are copied
// into 32 free units, mapped with access where they were, and its block goes to the pool. A touch costs nothing then. It is treated as a
// pinned slot in units: never made whole, never idle or in the swap store, its cold units packed one by one (PinLook), which makes room to
// settle more. Freed whole by the game it is an ordinary slot again (SettleEnd). At most so many MiB of slots.
std::uint8_t* settled = nullptr; // per slot (changed under its lock)
std::size_t settled_slots = 0;
std::atomic<std::size_t> settled_now{0};
std::atomic<std::uint64_t> settled_made{0}, settled_ended{0};
std::atomic<std::uint32_t>* ViewPins(SparseRange& range) noexcept;
std::size_t SettleMost() noexcept {
    static const std::size_t most = PinLevel() >= 2 ? (EnvOr("EDEN_CRAM_SETTLE_MIB", SettleDefaultMib) << 20) / SparseSlot : 0;
    return most;
}
void SettleEnd(SparseRange& range, std::size_t slot) noexcept {
    if (settled_now.load(std::memory_order_relaxed) == 0 || slot >= settled_slots || settled[slot] == 0) return;
    auto* const pins = view_pins.load(std::memory_order_acquire);
    if (pins[slot].load(std::memory_order_acquire) != 1) return; // (a view shows some of it: it stays, zeroed)
    settled[slot] = 0;
    pins[slot].store(0, std::memory_order_release);
    settled_now.fetch_sub(1, std::memory_order_relaxed);
    settled_ended.fetch_add(1, std::memory_order_relaxed);
    DropSlotAliases(range, slot);
}
// An Idle slot (locked; pack_mutex held). False: it stays as it was.
bool SettleSlot(SparseRange& range, std::size_t slot, std::atomic<std::uint32_t>* pins) noexcept {
    const std::uintptr_t at = SlotAddress(range, slot);
    std::uint32_t taken[SwapUnits];
    std::size_t got = 0;
    while (got < SwapUnits && UnitTake(&taken[got], UnitSlabs - 1)) ++got; // (no new slab)
    const auto leave = [&]() noexcept {
        while (got-- > 0) (void)UnitGive(taken[got]);
        if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_NONE) != 0) std::abort();
        return false;
    };
    if (got != SwapUnits || mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_READ) != 0) return leave();
    for (std::size_t u = 0; u < SwapUnits; ++u) std::memcpy(UnitView(taken[u]), reinterpret_cast<const void*>(at + u * SwapUnit), SwapUnit);
    DropSlotAliases(range, slot);
    const int reserved = ReserveOver(reinterpret_cast<void*>(at), SparseSlot, SparseSlot);
    if (reserved == -1) return leave();
    if (reserved != 1) std::abort(); // unmapped and not reserved: another mapping could land in the guest's range
    const std::int64_t physical = std::exchange(range.physical[slot], -1);
    for (std::size_t u = 0; u < SwapUnits; ++u) {
        if (!MapUnit(at + u * SwapUnit, PROT_READ | PROT_WRITE, UnitPhysical(taken[u]))) std::abort();
        swap_units[slot * SwapUnits + u] = UnitHere | taken[u];
        unit_bytes[slot * SwapUnits + u] = 0;
        slab_owner[taken[u]] = static_cast<std::uint32_t>(slot * SwapUnits + u + 1);
    }
    unit_slots[slot] = {0xFFFFFFFFu, 0, 0, 0};
    unit_poor[slot] = 0;
    packed_slots.load(std::memory_order_acquire)[slot] = {nullptr, 0, 0, 0, true};
    packed_count.fetch_add(1, std::memory_order_relaxed);
    if (PinTable* const table = pin_table.load(std::memory_order_acquire); table != nullptr)
        for (std::size_t u = 0; u < SwapUnits; ++u) table->units[slot * SwapUnits + u].hash = 0;
    settled[slot] = 1;
    pins[slot].fetch_add(1, std::memory_order_acq_rel);
    settled_now.fetch_add(1, std::memory_order_relaxed);
    settled_made.fetch_add(1, std::memory_order_relaxed);
    if (sceKernelReleaseDirectMemory(physical, SparseSlot) != 0) std::abort();
    NoteTouched(slot);
    return true;
}
void Settle(SparseRange& range, std::size_t slots) noexcept {
    constexpr std::size_t Most = 96, Keep = 128; // slots a look; units left free: for faults, and a block of the store
    if (!UnitsReady() || idle_since == nullptr) return;
    static std::size_t from = 0;
    auto* const pins = ViewPins(range);
    if (pins == nullptr || pin_table.load(std::memory_order_acquire) == nullptr) return;
    if (settled == nullptr) {
        settled = new (std::nothrow) std::uint8_t[view_pin_slots]();
        if (settled == nullptr) return;
        settled_slots = view_pin_slots;
    }
    const std::size_t free_before = UnitsFree(), first = from;
    std::size_t done = 0;
    slots = std::min(slots, settled_slots);
    for (std::size_t n = 0; n < slots && done < Most && UnitsFree() >= Keep + SwapUnits && settled_now.load(std::memory_order_relaxed) < SettleMost(); ++n) {
        const std::size_t slot = (first + n) % slots;
        // (One that packs is left to the pass, which has had it by then.)
        if (SlotState(range, slot) != SlotIdle || (unit_poor[slot] == 0 && ColdNow() - idle_since[slot] < 20)) continue;
        if (pack_waiters.load(std::memory_order_acquire) != 0) break; // (a request for memory goes first)
        const std::lock_guard pack_lock{pack_mutex};
        holding_pack = true;
        struct Held { ~Held() { holding_pack = false; } } held;
        const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
        if (table == nullptr) return;
        if (!TryLockSlot(range, slot)) continue;
        std::uint8_t state = SlotState(range, slot);
        if (state == SlotIdle && table[slot].swap == 0 && !GpuKeepsSlot(slot) && !IsBorrowed(slot) && SettleSlot(range, slot, pins)) {
            state = SlotPacked;
            ++done, from = slot + 1;
        }
        UnlockSlot(range, slot, state);
    }
    static std::uint32_t reported = 0;
    const std::uint32_t now = ColdNow();
    if (reported != 0 && now - reported < 60) return;
    reported = std::max<std::uint32_t>(now, 1);
    std::size_t here = 0;
    for (std::size_t slot = 0; slot < slots; ++slot)
        if (settled[slot] != 0) here += static_cast<std::size_t>(__builtin_popcount(unit_slots[slot].here));
    const std::size_t count = settled_now.load(std::memory_order_relaxed);
    char line[320];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM_SETTLE now=%zuMiB of %zuMiB, blocks that went back so far=%lluMiB, ended=%llu slots | they have units=%zuMiB, given up=%zuMiB | "
        "this look: slots=%zu, slabs free %zu -> %zuMiB, slabs=%zuMiB\n",
        count * (SparseSlot >> 20), SettleMost() * (SparseSlot >> 20),
        static_cast<unsigned long long>(settled_made.load(std::memory_order_relaxed) * (SparseSlot >> 20)),
        static_cast<unsigned long long>(settled_ended.load(std::memory_order_relaxed)), here * SwapUnit >> 20,
        count * SwapUnits > here ? (count * SwapUnits - here) * SwapUnit >> 20 : 0, done, free_before * SwapUnit >> 20,
        UnitsFree() * SwapUnit >> 20, slab_held.load(std::memory_order_relaxed) >> 20);
    if (length > 0) Report(line);
}
// Data of the packed store moves out of blocks of the pool into blocks made of the units given up, as far as those go, and the emptied
// blocks go back (what StoreCompact does for blocks nearly empty).
void StoreToUnits(SparseRange& range, std::size_t slots) noexcept {
    if (pack_waiters.load(std::memory_order_acquire) != 0) return;
    const std::lock_guard pack_lock{pack_mutex};
    holding_pack = true;
    struct Held { ~Held() { holding_pack = false; } } held;
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    if (table == nullptr || store_base == 0) return;
    // As many blocks as the free units make, less three (64 units stay free, and what is moved does not fill the new blocks): 126 MiB at most.
    std::size_t blocks = std::min<std::size_t>(UnitsFree() / SwapUnits, 66);
    if (blocks < 4) return;
    blocks -= 3;
    static bool leaving[StoreBlocks];
    std::memset(leaving, 0, sizeof(leaving));
    std::size_t chosen = 0;
    for (std::size_t i = StoreBlocks; i-- > 0 && chosen < blocks;)
        if (store_physical[i] >= 0 && !store_in_units[i] && i != store_current) leaving[i] = true, ++chosen;
    if (chosen == 0) return;
    if (store_current < StoreBlocks && !store_in_units[store_current]) store_current = StoreBlocks; // (the next piece begins a block of units)
    std::size_t moved = 0;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        if (pack_waiters.load(std::memory_order_acquire) != 0) break;
        if (SlotState(range, slot) != SlotPacked) continue;
        void* const data = table[slot].data; // (looked at again under the slot's lock)
        if (data == nullptr || !leaving[(reinterpret_cast<std::uintptr_t>(data) - store_base) / StoreBlock]) continue;
        const std::uint32_t size = table[slot].size;
        if ((store_current == StoreBlocks || store_used[store_current] + size > StoreBlock) && UnitsFree() < 64 + SwapUnits) break; // (never into the pool)
        if (!TryLockSlotRaw(range, slot)) continue;
        const std::uint8_t state = SlotState(range, slot);
        if (state == SlotPacked && table[slot].data == data && table[slot].size == size) {
            if (void* const fresh = StoreAlloc(size, nullptr); fresh != nullptr) {
                std::memcpy(fresh, data, size);
                table[slot].data = fresh;
                StoreRelease(data, size);
                moved += size;
            }
        }
        UnlockSlot(range, slot, state);
    }
    if (moved != 0) {
        store_compacted.fetch_add(moved, std::memory_order_relaxed);
        StoreReclaim();
    }
}
// (EDEN_CRAM_PIN_UNITS=3) The free units the packed store has no use for lie among those a view of the GPU's holds in place, so their
// slabs cannot go back (run 387u: 297 to 398 MiB of them, with no block of the store left in the pool). Idle slots that do not pack, left
// alone for a minute, move into them as they are, and their own blocks go to the pool: a copy of 2 MiB each, and one more when the slot is touched again.
std::atomic<std::uint64_t> cold_moved{0};
void ColdToUnits(SparseRange& range, std::size_t slots) noexcept {
    constexpr std::uint32_t LeftAlone = 60;
    constexpr std::size_t Most = 64, Keep = 128; // slots a look; units: 64 for faults, a block of the store, and some
    static std::size_t from = 0; // (one thread looks)
    if (!UnitsReady()) return;
    const std::size_t first = from;
    std::size_t done = 0;
    for (std::size_t n = 0; n < slots && done < Most && UnitsFree() >= Keep + SwapUnits; ++n) {
        const std::size_t slot = (first + n) % slots;
        const std::uint32_t now = ColdNow();
        if (SlotState(range, slot) != SlotIdle || unit_poor[slot] == 0 || now - idle_since[slot] < LeftAlone || GpuSourceRecent(slot, now)) continue;
        if (pack_waiters.load(std::memory_order_acquire) != 0) break; // (a request for memory goes first)
        const std::lock_guard pack_lock{pack_mutex};
        holding_pack = true;
        struct Held { ~Held() { holding_pack = false; } } held;
        const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
        if (table == nullptr) return;
        if (!TryLockSlot(range, slot)) continue;
        const std::uint8_t state = SlotState(range, slot);
        if (state != SlotIdle || table[slot].swap != 0 || GpuKeepsSlot(slot) || SlotPinned(slot) || IsBorrowed(slot)) {
            UnlockSlot(range, slot, state);
            continue;
        }
        if (PackSlotUnits(range, slot, Swap::No, true)) ++done, from = slot + 1;
    }
    cold_moved.fetch_add(done, std::memory_order_relaxed);
}
void PinUnitsReport(std::size_t pinned, const std::size_t (&away)[2], std::size_t slots) noexcept {
    char line[520];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM_PIN_UNITS level=%u pinned=%zuMiB given up now zero=%zuMiB packed=%zuMiB in slots=%zu | given up so far=%llu units, brought back for a view=%llu | "
        "slabs free=%zuMiB, store in units=%zuMiB in blocks of the pool=%zuMiB | cold slots moved into free units so far=%llu\n",
        PinLevel(), pinned * (SparseSlot >> 20), away[0] * SwapUnit >> 20, away[1] * SwapUnit >> 20, slots,
        static_cast<unsigned long long>(pin_given.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(pin_view_backs.load(std::memory_order_relaxed)), UnitsFree() * SwapUnit >> 20,
        store_units_held.load(std::memory_order_relaxed) >> 20, store_held.load(std::memory_order_relaxed) >> 20,
        static_cast<unsigned long long>(cold_moved.load(std::memory_order_relaxed)));
    if (length > 0) Report(line);
}
#endif
// (EglantinePS5) EDEN_CRAM_PIN_PACE (default 1; 0 = as before: all of it at once): the look goes over the slots in slices, one each time the scanner
// wakes (every 2 s while a look is under way), with a pause of 3 ms after each slot that gave something up. At once it took 200 to 800 slots
// from the window within a second or two, and the game's cores had them all to fault back in the same frames.
std::size_t pin_look_at = 0; // the slot the look goes on with; 0: none is under way
// (EglantinePS5) EDEN_CRAM_PIN_PLENTY_MIB (default 0: off, as before; headless/main.cpp sets 896 for an adventure game): units of pinned slots keep
// their memory while the pool (its free 2 MiB pieces and the reserve) has that much. They are packed once it has less, until it has 256 MiB
// more again. Units of zeroes cost nothing to keep nor much to bring back: those go as soon as there is less than EDEN_CRAM_PIN_PLENTY_ZERO_MIB (2048).
// Runs 421a, run 421b: about 450 MiB of units were packed minutes before the village, with 1.9 GiB free; 8,200 units (515 MiB) came
// back as it was entered, two thirds of them within three seconds; the game's cores waited 90 to 190 us for each they faulted on. So the packing had no memory left to show
// for it when the pool was short, 10 s later. The same at 195 s, with 3.7 GiB free before. What a look keeps is counted (pin_kept): the
// headroom's goal (KeepHeadroom) is less by it, or the keeper would pack other slots in its place.
std::atomic<std::size_t> pin_kept{0}; // bytes the last whole look would have packed
std::atomic<bool> pin_catch_up{false}; // the pool fell under the mark: what was kept goes now, by looks a quarter of a second apart
struct PinPlenty { bool keep_all, keep_zero; };
// The hysteresis alone, for tools/check-pin-plenty.py. ready 0: the pool could not be read.
constexpr PinPlenty PinPlentyNow(std::size_t ready, std::size_t mark, std::size_t zero_mark, bool kept_before) noexcept {
    if (mark == 0 || ready == 0) return {false, false};
    const bool keep = ready >= mark + (kept_before ? 0 : std::size_t{256} << 20);
    return {keep, keep && ready >= zero_mark};
}
#ifdef PS5_NATIVE
extern "C" [[gnu::weak]] std::size_t eden_pool_reserve_held(void);
// The scanner's thread only, before each slice of a look, and every 2 s while there is something kept.
PinPlenty PinPlentyLook() noexcept {
    static bool before = true;
    const std::size_t mark = PinLevel() != 0 ? EnvOr("EDEN_CRAM_PIN_PLENTY_MIB", 0) << 20 : 0;
    if (mark == 0) return {false, false};
    const std::size_t pieces = PoolFreePieces();
    const std::size_t ready = pieces + (pieces != 0 && &eden_pool_reserve_held != nullptr ? eden_pool_reserve_held() : 0);
    const PinPlenty plenty = PinPlentyNow(ready, mark, EnvOr("EDEN_CRAM_PIN_PLENTY_ZERO_MIB", 2048) << 20, before);
    const std::size_t kept = pin_kept.load(std::memory_order_relaxed);
    if (plenty.keep_all != before) {
        before = plenty.keep_all;
        pin_look_at = 0; // (from the first slot again)
        pin_catch_up.store(!plenty.keep_all && kept != 0, std::memory_order_relaxed);
        static unsigned told = 0;
        char line[160];
        const int length = std::snprintf(line, sizeof(line), "EDEN_CRAM_PIN_PLENTY %s: ready=%zuMiB, kept until now=%zuMiB\n",
                                         plenty.keep_all ? "units keep their memory" : "units are packed", ready >> 20, kept >> 20);
        if (length > 0 && told++ < 64) Report(line);
    }
    if (!plenty.keep_all) pin_kept.store(0, std::memory_order_relaxed);
    return plenty;
}
#endif
void PinLook(SparseRange& range) noexcept {
#ifdef PS5_NATIVE
    static const bool pace = EnvOr("EDEN_CRAM_PIN_PACE", 1) != 0;
    constexpr std::size_t SliceSlots = 512, SlicePinned = 192;
    constexpr std::uint32_t LookSeconds = 30, StillSeconds = 60;
    constexpr int PinMinUnits = 4;
    static std::uint32_t last = 0, reported = 0;
    static std::size_t turn = 0;
    static std::vector<char> packed;
    PinTable* const table = pin_table.load(std::memory_order_acquire);
    const std::uint32_t now = ColdNow();
    if (table == nullptr) return;
    const PinPlenty plenty = PinPlentyLook(); // (may begin the look again)
    static std::size_t pinned = 0, unseen = 0, holed = 0, away[2] = {};
    if (pin_look_at == 0) {
        if (last != 0 && now - last < LookSeconds && !pin_catch_up.load(std::memory_order_relaxed)) return;
        last = std::max<std::uint32_t>(now, 1);
        ++turn;
        pinned = unseen = holed = away[0] = away[1] = 0;
    }
    if (packed.empty()) packed.resize(SwapUnit + 1024);
    static std::size_t kept_units = 0; // (EDEN_CRAM_PIN_PLENTY_MIB)
    if (pin_look_at == 0) kept_units = 0;
    const std::uint64_t start_ns = SwapNow();
    const std::size_t slots = std::min<std::size_t>((range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot, view_pin_slots);
    std::size_t slot = pin_look_at;
    const std::size_t slice_end = pace ? std::min(slots, slot + SliceSlots) : slots, slice_pinned = pinned + (pace ? SlicePinned : slots);
    for (; slot < slice_end && pinned < slice_pinned; ++slot) {
        PinUnit* const units = &table->units[slot * SwapUnits];
        const std::uint8_t seen = SlotState(range, slot);
        const bool in_units = PinnedUnits(slot, seen);
        if (!SlotPinned(slot) || (seen != SlotOwn && seen != SlotHoled && !in_units)) {
            for (std::size_t u = 0; u < SwapUnits && PinMarked(slot) == 0; ++u) units[u].hash = 0;
            continue;
        }
        ++pinned;
        const std::uintptr_t at = SlotAddress(range, slot);
        const std::uint32_t before = in_units ? ~unit_slots[slot].here : PinMarked(slot);
        std::uint32_t take = 0;
        for (std::size_t u = 0; u < SwapUnits; ++u) {
            if (before >> u & 1) continue;
            PinUnit& unit = units[u];
            if (unit.shown.load(std::memory_order_relaxed) != 0) {
                unit.hash = 0;
                continue;
            }
            // (Not locked: only this thread marks units, and what is read here is a hint, looked at again below.)
            const std::uint32_t hash = PinHash(reinterpret_cast<const std::uint8_t*>(at + u * SwapUnit));
            if (hash != unit.hash) unit.hash = hash, unit.since = now, unit.poor = 0;
            else if (unit.poor != 0 && now < unit.poor) continue;
            else if (now - unit.since >= (hash == PinZero ? LookSeconds : StillSeconds) && (hash == PinZero || PinLevel() != 1)) {
                // (EDEN_CRAM_PIN_PLENTY_MIB; its time stands, so it goes at the first look once the pool has less)
                if (hash == PinZero ? plenty.keep_zero : plenty.keep_all) ++kept_units;
                else take |= 1u << u;
            }
        }
        if (PinLevel() != 0) { // (EDEN_CRAM_PIN_UNITS)
            std::uint32_t gone = before;
            if (take != 0 && __builtin_popcount(take | before) >= PinMinUnits) gone |= PinFree(range, slot, take, units);
            if (pace && (gone & ~before) != 0) {
                const timespec pause{0, 3'000'000};
                nanosleep(&pause, nullptr);
            }
            holed += gone != 0;
            for (std::uint32_t mask = gone; mask != 0; mask &= mask - 1)
                ++away[swap_units[slot * SwapUnits + static_cast<std::size_t>(__builtin_ctz(mask))] == UnitZero ? 0 : 1];
            continue;
        }
        std::uint32_t marked = before;
        const bool compare = before != 0 && (slot + turn) % 4 == 0;
        if (((take != 0 && __builtin_popcount(take | before) >= PinMinUnits) || compare) && TryLockSlotRaw(range, slot)) {
            const std::uint8_t state = SlotState(range, slot);
            marked = state == SlotHoled ? PinMarked(slot) : 0;
            if (compare && marked != 0) {
                if (void* const view = MapView(range.physical[slot], SparseSlot, PROT_READ, SparseSlot); view != nullptr) {
                    for (std::uint32_t mask = marked; mask != 0; mask &= mask - 1) {
                        const auto u = static_cast<std::size_t>(__builtin_ctz(mask));
                        const std::uint32_t hash = PinHash(static_cast<const std::uint8_t*>(view) + u * SwapUnit);
                        pin_counts.verified.fetch_add(1, std::memory_order_relaxed);
                        if (hash != units[u].hash) PinChanged(at + u * SwapUnit), units[u].hash = hash; // (counted once)
                    }
                    UnmapView(view, SparseSlot);
                }
            }
            if (!SlotPinned(slot) || (state != SlotOwn && state != SlotHoled)) take = 0;
            for (std::size_t u = 0; u < SwapUnits; ++u)
                if (units[u].shown.load(std::memory_order_relaxed) != 0) take &= ~(1u << u);
            if (take != 0) {
                DropSlotAliases(range, slot);
                // The GPU works with the CPU's mappings that have its protection bits: the backing's must have none.
                void *start = nullptr, *end = nullptr;
                std::uint32_t protection = 0;
                if (&sceKernelQueryMemoryProtection != nullptr &&
                    sceKernelQueryMemoryProtection(reinterpret_cast<void*>(at), &start, &end, &protection) == 0 && (protection & 0x30) != 0)
                    pin_counts.gpu_bits.fetch_add(1, std::memory_order_relaxed);
            }
            void* const view = take != 0 ? MapView(range.physical[slot], SparseSlot, PROT_READ, SparseSlot) : nullptr;
            if (view != nullptr) {
                // The slot's mapping goes whole first (a large mapping is not split: MakeFine), then what is not marked is mapped again. A
                // thread that touches it meanwhile waits for the lock.
                if (ReserveOver(reinterpret_cast<void*>(at), SparseSlot, SparseSlot) != 1) std::abort();
                for (std::uint32_t mask = take; mask != 0; mask &= mask - 1) {
                    const auto u = static_cast<std::size_t>(__builtin_ctz(mask));
                    const auto* const bytes = static_cast<const std::uint8_t*>(view) + u * SwapUnit;
                    if (PinHash(bytes) != units[u].hash) { // (written meanwhile)
                        units[u].hash = 0;
                        continue;
                    }
                    const bool zero = units[u].hash == PinZero;
                    const std::uint64_t nth = pin_counts.marked[zero ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
                    if (!zero && nth % 16 == 0 && &LZ4_compress_default != nullptr) {
                        const int size = LZ4_compress_default(reinterpret_cast<const char*>(bytes), packed.data(), static_cast<int>(SwapUnit), static_cast<int>(packed.size()));
                        pin_counts.sampled.fetch_add(1, std::memory_order_relaxed);
                        pin_counts.sampled_to.fetch_add(size > 0 ? std::min<std::size_t>(static_cast<std::size_t>(size), SwapUnit) : SwapUnit, std::memory_order_relaxed);
                    }
                    units[u].marked = now;
                    marked |= 1u << u;
                }
                UnmapView(view, SparseSlot);
                for (std::size_t first = 0; first < SwapUnits;) {
                    std::size_t end = first + 1;
                    while (end < SwapUnits && (marked >> end & 1) == (marked >> first & 1)) ++end;
                    if (!(marked >> first & 1) && !PinMap(at + first * SwapUnit, (end - first) * SwapUnit, PROT_READ | PROT_WRITE,
                                                          range.physical[slot] + static_cast<std::int64_t>(first * SwapUnit)))
                        std::abort();
                    first = end;
                }
            }
            if (state == SlotOwn || state == SlotHoled) table->marks[slot].store(marked, std::memory_order_relaxed);
            UnlockSlot(range, slot, marked != 0 ? static_cast<std::uint8_t>(SlotHoled) : state);
        }
        holed += marked != 0;
        for (std::size_t u = 0; u < SwapUnits; ++u) {
            unseen += units[u].shown.load(std::memory_order_relaxed) == 0;
            if (marked >> u & 1) ++away[units[u].hash == PinZero ? 0 : 1];
        }
    }
    pin_look_at = slot < slots ? slot : 0;
    if (pin_look_at != 0) return;
    pin_kept.store(plenty.keep_all ? kept_units * SwapUnit : 0, std::memory_order_relaxed);
    pin_catch_up.store(false, std::memory_order_relaxed);
    if (PinLevel() != 0) StoreToUnits(range, slots);
    if (SettleMost() != 0) Settle(range, slots);
    else if (PinLevel() >= 3) ColdToUnits(range, slots);
    if (reported != 0 && now - reported < 60) return;
    reported = std::max<std::uint32_t>(now, 1);
    if (PinLevel() != 0) return PinUnitsReport(pinned, away, holed);
    const auto mib = [](std::size_t count) { return count * SwapUnit >> 20; };
    const auto n = [](const std::atomic<std::uint64_t>& value) { return static_cast<unsigned long long>(value.load(std::memory_order_relaxed)); };
    const std::uint64_t sampled = pin_counts.sampled.load(std::memory_order_relaxed);
    const auto& zero = pin_counts.back[0];
    const auto& still = pin_counts.back[1];
    char line[800];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM_PIN_CHECK pinned=%zuMiB units_not_shown=%zuMiB would_be_free=%zuMiB (zero=%zuMiB unwritten=%zuMiB, LZ4 %llu%%) in slots=%zu | "
        "marked so far zero=%llu unwritten=%llu | back: zero read=%llu write=%llu view=%llu service=%llu unpinned=%llu, unwritten read=%llu write=%llu "
        "view=%llu service=%llu unpinned=%llu | touched by renderer=%llu game=%llu other=%llu, within 10 s=%llu 60 s=%llu | "
        "changed with no fault=%llu (last %#llx) of compared=%llu, gpu_bits=%llu | look_ms=%llu\n",
        pinned * (SparseSlot >> 20), mib(unseen), mib(away[0] + away[1]), mib(away[0]), mib(away[1]),
        static_cast<unsigned long long>(sampled != 0 ? pin_counts.sampled_to.load(std::memory_order_relaxed) * 100 / (sampled * SwapUnit) : 0), holed,
        n(pin_counts.marked[0]), n(pin_counts.marked[1]), n(zero[PinRead]), n(zero[PinWrite]), n(zero[PinView]), n(zero[PinService]), n(zero[PinUnpinned]),
        n(still[PinRead]), n(still[PinWrite]), n(still[PinView]), n(still[PinService]), n(still[PinUnpinned]), n(pin_counts.readers[WaitRenderer]),
        n(pin_counts.readers[WaitGuest]), n(pin_counts.readers[WaitOther]), n(pin_counts.soon[0]), n(pin_counts.soon[1]), n(pin_counts.changed),
        static_cast<unsigned long long>(pin_counts.changed_at.load(std::memory_order_relaxed)), n(pin_counts.verified), n(pin_counts.gpu_bits),
        static_cast<unsigned long long>((SwapNow() - start_ns) / 1'000'000));
    if (length > 0) Report(line);
#else
    (void)range;
#endif
}

