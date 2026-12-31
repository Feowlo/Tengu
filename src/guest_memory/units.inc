// SPDX-License-Identifier: GPL-3.0-or-later
// units.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Units: a packed slot kept as 32 units of 64 KiB, each compressed or stored by itself, so that a touch brings back one unit and not the slot.
// Owns: the slabs of 64 KiB units (SlabStart, UnitTake, UnitGive), a slot's units (unit_slots), zstd's contexts for them.
// Lock: the slot's for its units; a spin lock for the slabs.
// Called by: borrow.inc (units coming back), pack_units.inc (going), pinned slots by way of pins.inc.

// ---- Units: a packed slot in 64 KiB units ----
// After PS5_Lichii's guest memory (mihawk, codeberg.org/mihawk/PS5_Lichii, src/common/host_memory.cpp:
// Ps5TrimZeroUnits, Ps5CommitOnTouch), which keeps all of the guest's memory in 64 KiB units, packs
// the cold ones with zstd, sends those that will not pack to the swap store, and brings one unit
// back at a touch. Here memory in use stays in 2 MiB blocks: the driver takes the pool in 2 MiB
// pieces, and a slot in use is one mapping. It is the slot nothing touches that goes in units:
//   - a unit of zeroes keeps nothing;
//   - a unit zstd brings to UnitPackMax or less stays in memory, in the slot's piece of the packed store;
//   - a unit whose bytes the swap store holds, or may be given (a request after a failed
//     allocation; EDEN_SWAP_PASS=2), is there;
//   - a unit that could only go with a write nobody asked for stays, in a unit of memory of its own.
// Such a slot is Packed and has no block, and its address space is a reservation. A touch brings
// back the unit touched and no other: 64 KiB of memory and one read, where a slot packed whole
// took 2 MiB and 32. That is what a touch costs in Lichii, and why its pass can send memory ahead
// of need: here the same pass ended a racing game sessions while a touch brought 2 MiB back.
//
// Units of memory come from slabs, 2 MiB blocks of the pool cut in 32, so that what units give
// back returns to the pool in pieces the driver can take. A slab keeps a view of its own; units are
// filled and read through it. A unit with memory is mapped at its address (awake), or not mapped at
// all (idle): taking access away is one reservation over the whole slot, giving it back one mapping
// (Lichii's docs/ps5/kernel-calls.md: a map costs 2 us, a protection change 26 to 43). Units still
// idle after IdleSeconds go the way the slot's others went. A slot whose 32 units all have memory
// again is made whole (Own).
//
// With the 64-bit fastmem window (range.aliases) a touch brings the whole slot back, as before: the
// window shows a slot's block, and a slot in units has none.
// EDEN_CRAM_UNITS=0: slots are packed whole, as before (LZ4, or all of the slot in the swap store).
// A slot goes in units when that gives back this much; less, with units that stay, is not worth a
// slot in pieces.
constexpr std::size_t UnitMinGain = std::size_t{512} << 10;
struct UnitSlot {
    std::uint32_t here = 0;       // units with memory of their own (a slab unit; swap_units has which)
    std::uint32_t idle = 0;       // of those: not mapped now
    std::uint32_t idle_since = 0; // when its units were last made idle (ColdNow)
    std::uint32_t dead = 0;       // bytes of the slot's packed piece whose units came back
    std::uint32_t window_zero = 0; // (EDEN_CRAM_PIN_QUIET) units the window may show as the zero block (a superset)
    std::uint32_t back_at = 0;    // (EDEN_CRAM_BACK_RUN) ColdNow() when a fault last brought a unit back,
    std::uint32_t back_next = 0;  // and the unit after it
};
UnitSlot* unit_slots = nullptr;       // per slot (made with the packed table; the slot's lock)
std::uint16_t* unit_bytes = nullptr;  // per unit: its bytes in the slot's packed piece
std::uint8_t* unit_poor = nullptr;    // per slot: little of it would go without a write (until it is written)
std::atomic<std::uint64_t> unit_slots_made{0}, unit_backs{0}, unit_zero_reads{0}, unit_woken{0}, unit_evicted{0};
std::atomic<std::uint64_t> unit_moved{0}, unit_whole{0}, unit_packed{0}, unit_stayed{0}, unit_back_ns{0};

bool UnitsWanted() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_UNITS");
        return value == nullptr || value[0] != '0';
    }();
    return on && &ZSTD_createCCtx != nullptr && &ZSTD_createDCtx != nullptr && &ZSTD_compressCCtx != nullptr &&
           &ZSTD_decompressDCtx != nullptr && &ZSTD_isError != nullptr;
}
// One context to pack with (pack_mutex), eight to unpack with (fault handlers, which must not
// allocate: they are made here, once).
ZSTD_CCtx_s* unit_cctx = nullptr;
constexpr std::size_t UnitDctxs = 8;
std::atomic<ZSTD_DCtx_s*> unit_dctx[UnitDctxs];
std::atomic<bool> unit_zstd_ready{false};
bool UnitZstdStart() noexcept {
    if (unit_zstd_ready.load(std::memory_order_acquire)) return true;
    if (!UnitsWanted()) return false;
    if (unit_cctx == nullptr) unit_cctx = ZSTD_createCCtx();
    if (unit_cctx == nullptr) return false;
    for (auto& context : unit_dctx)
        if (context.load(std::memory_order_relaxed) == nullptr) {
            ZSTD_DCtx_s* const made = ZSTD_createDCtx();
            if (made == nullptr) return false;
            context.store(made, std::memory_order_release);
        }
    unit_zstd_ready.store(true, std::memory_order_release);
    return true;
}
bool UnitUnzstd(void* to, const void* from, std::size_t size) noexcept {
    for (unsigned turns = 0;;) {
        for (auto& context : unit_dctx) {
            ZSTD_DCtx_s* const taken = context.exchange(nullptr, std::memory_order_acquire);
            if (taken == nullptr) continue;
            const std::size_t out = ZSTD_decompressDCtx(taken, to, SwapUnit, from, size);
            context.store(taken, std::memory_order_release);
            return out == SwapUnit;
        }
        WaitTurn(turns); // all eight are unpacking
    }
}

// What each unit in `mask` of the 2 MiB at `bytes` becomes when it leaves (pack_mutex held): units[u]
// gets UnitZero, UnitPacked | its place in `packed` (sizes[u] bytes; `packed` is SparseSlot long and
// filled from `used` on), a slot of the swap store + 1, or 0 for a unit that stays: it would need a
// write that `writes`, the budget or the store's room do not allow. Returns the new `used`.
std::size_t UnitsOut(const std::uint8_t* bytes, std::uint32_t mask, std::uint32_t* units, std::uint16_t* sizes,
                     std::uint8_t* packed, std::size_t used, SwapWrites writes, bool* wrote) noexcept {
    std::uint64_t hashes[SwapUnits];
    std::uint32_t fresh = 0;
    std::size_t found = 0, zeroes = 0;
    swap_sent = false;
    if (SwapOn()) SwapWriteCatchUp(writes);
    const bool store = SwapOn();
    if (store && writes != SwapWrites::None) SwapMakeRoom(); // (EglantinePS5, EDEN_SWAP_REUSE: before anything is looked up)
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        if (!(mask >> unit & 1)) continue;
        const std::uint8_t* const here = bytes + unit * SwapUnit;
        units[unit] = 0;
        sizes[unit] = 0;
        if (SwapUnitZero(here)) {
            units[unit] = UnitZero;
            ++zeroes;
            continue;
        }
        // (A capacity of UnitPackMax: zstd gives up where the unit would be larger.)
        const std::size_t size = used + UnitPackMax <= SparseSlot && unit_cctx != nullptr
                                     ? ZSTD_compressCCtx(unit_cctx, packed + used, UnitPackMax, here, SwapUnit, 1) : 0;
        if (size != 0 && !ZSTD_isError(size) && size <= UnitPackMax) {
            units[unit] = UnitPacked | static_cast<std::uint32_t>(used);
            sizes[unit] = static_cast<std::uint16_t>(size);
            used += size;
            continue;
        }
        if (!store) continue;
        hashes[unit] = SwapUnitHash(here);
        units[unit] = SwapFind(here, hashes[unit]);
        if (units[unit] != 0) ++found;
        else if (writes != SwapWrites::None) fresh |= 1u << unit;
    }
    if (fresh != 0) {
        const std::size_t count = static_cast<std::size_t>(__builtin_popcount(fresh));
        if (!SwapWriteMayGo(writes) || (writes == SwapWrites::Budget && !BackgroundWriteMayGo())) {
            swap_refused = true; // (EglantinePS5, EDEN_SWAP_READS_FIRST: the keeper's write waits while the store is being read)
        } else if (!StoreRoomFor(count)) {
            swap_full.fetch_add(1, std::memory_order_relaxed);
            swap_refused = true;
        } else if (!SwapBudget(count * SwapUnit, writes == SwapWrites::Urgent)) {
            swap_refused = true;
        } else {
            // One write for them, side by side (SwapOutSlot has why).
            std::uint64_t gathered[SwapUnits];
            std::size_t next = 0;
            swap_gather_kept = 0;
            for (std::size_t unit = 0; unit < SwapUnits; ++unit)
                if (fresh >> unit & 1) {
                    gathered[next] = hashes[unit];
                    std::memcpy(swap_gather + next * SwapUnit, bytes + unit * SwapUnit, SwapUnit);
                    ++next;
                }
            swap_append_background = writes == SwapWrites::Budget;
            const std::uint32_t first = SwapAppend(swap_gather, gathered, count);
            swap_append_background = false;
            if (first == SwapLater) {
                swap_refused = swap_sent = true; // (EglantinePS5: these units stay; they go once the store has them)
            } else if (first == 0) {
                SwapOff("a write failed");
            } else {
                next = 0;
                for (std::size_t unit = 0; unit < SwapUnits; ++unit)
                    if (fresh >> unit & 1) units[unit] = first + static_cast<std::uint32_t>(next++);
                if (wrote != nullptr) *wrote = true;
            }
        }
    }
    swap_found.fetch_add(found, std::memory_order_relaxed);
    swap_zero_units.fetch_add(zeroes, std::memory_order_relaxed);
    return used;
}
// A unit's 64 KiB into `to`, from its record (not one with memory of its own): zeroes, its bytes in
// the slot's packed piece, or its slot of the swap store, checked against the hash the store's
// index has for it. A fault handler: no lock, nothing allocated. False when they did not come back
// as they went.
bool UnitFill(std::uint8_t* to, std::uint32_t record, std::uint16_t size, const std::uint8_t* piece) noexcept {
    if (record == UnitZero) {
        std::memset(to, 0, SwapUnit);
        return true;
    }
    if (record & UnitPacked) return piece != nullptr && UnitUnzstd(to, piece + (record & UnitIndex), size);
    if (record == 0 || record > AssetBase + AssetMaxSlots) return false;
    const std::uint32_t id = record - 1;
    if (IsAssetId(id) ? id - AssetBase >= asset_count : id >= swap_count) return false;
    return SwapInRead(StoreFdOf(id), to, SwapUnit, StoreOffsetOf(id)) && SwapUnitHash(to) == StoreHashOf(id);
}
// (EglantinePS5) A record that names a slot of a store (not zeroes, not memory of its own, not the slot's packed piece).
bool StoreRecord(std::uint32_t record) noexcept {
    return record != 0 && record != UnitZero && (record & (UnitHere | UnitPacked)) == 0;
}
// (EglantinePS5, EDEN_SWAP_READ_BATCH, default 1; 0: a read for each unit, as before) The units in `mask` of a slot, all of them
// records of a store, read into `to` at their places: units that went to the store together lie there in a row (UnitsOut appends
// a slot's new units side by side), so each such run is one read, where it was one read of 64 KiB per unit: up to 32 reads for a
// slot that a fault brings back whole (UnpackUnits), each one queued behind whatever the storage is writing. Each unit is still
// checked against the hash the store's index has for it. A fault handler: no lock, nothing allocated. False when they did not
// come back as they went.
[[maybe_unused]] bool ReadBatchOn() noexcept {
    static const bool on = EnvOr("EDEN_SWAP_READ_BATCH", 1) != 0;
    return on;
}
[[maybe_unused]] bool UnitsFromStore(std::uint8_t* to, const std::uint32_t* records, std::uint32_t mask) noexcept {
    const auto known = [](std::uint32_t id) noexcept {
        return id < AssetBase + AssetMaxSlots && (IsAssetId(id) ? id - AssetBase < asset_count : id < swap_count);
    };
    for (std::size_t unit = 0; unit < SwapUnits;) {
        if (!(mask >> unit & 1)) {
            ++unit;
            continue;
        }
        const std::uint32_t id = records[unit] - 1;
        if (!StoreRecord(records[unit]) || !known(id)) return false;
        std::size_t end = unit + 1;
        while (end < SwapUnits && (mask >> end & 1) && StoreRecord(records[end]) && records[end] == records[end - 1] + 1 &&
               IsAssetId(records[end] - 1) == IsAssetId(id) && known(records[end] - 1))
            ++end;
        if (!SwapInRead(StoreFdOf(id), to + unit * SwapUnit, (end - unit) * SwapUnit, StoreOffsetOf(id))) return false;
        for (std::size_t u = unit; u < end; ++u)
            if (SwapUnitHash(to + u * SwapUnit) != StoreHashOf(records[u] - 1)) return false;
        unit = end;
    }
    return true;
}

#ifdef PS5_NATIVE
// Slabs: blocks of the pool cut into units. slab i is seen at slab_base + i * 2 MiB by the service
// alone, for as long as it has a unit taken.
constexpr std::size_t UnitSlabs = 4096;
std::uintptr_t slab_base = 0;
std::int64_t slab_physical[UnitSlabs];
std::uint32_t slab_used[UnitSlabs];
std::uint32_t* slab_owner = nullptr; // per unit of a slab: slot * SwapUnits + unit + 1 of who has it
std::atomic_flag slab_lock = ATOMIC_FLAG_INIT;
std::atomic<std::size_t> slab_held{0}, slab_units{0};
// (pack_mutex held; not in a fault handler)
bool SlabStart() noexcept {
    if (slab_base != 0) return true;
    if (slab_owner == nullptr) slab_owner = new (std::nothrow) std::uint32_t[UnitSlabs * SwapUnits]();
    if (slab_owner == nullptr) return false;
    void* address = reinterpret_cast<void*>(cpu_mapping_hint);
    if (sceKernelReserveVirtualRange(&address, UnitSlabs * SparseSlot, 0, SparseSlot) != 0) return false;
    for (std::size_t i = 0; i < UnitSlabs; ++i) slab_physical[i] = -1, slab_used[i] = 0;
    slab_base = reinterpret_cast<std::uintptr_t>(address);
    return true;
}
std::uint8_t* UnitView(std::uint32_t index) noexcept {
    return reinterpret_cast<std::uint8_t*>(slab_base + std::size_t{index} * SwapUnit);
}
std::int64_t UnitPhysical(std::uint32_t index) noexcept {
    return slab_physical[index / SwapUnits] + static_cast<std::int64_t>((index % SwapUnits) * SwapUnit);
}
// A unit of memory: from the first slab with room, else from a new one. `below`: only from slabs
// before that one, and no new slab (SlabCompact). False when the pool has no block.
bool UnitTake(std::uint32_t* index, std::size_t below = UnitSlabs) noexcept {
    Spin(slab_lock);
    std::size_t empty = UnitSlabs;
    for (std::size_t i = 0; i < below; ++i) {
        if (slab_physical[i] < 0) {
            if (empty == UnitSlabs) empty = i;
            continue;
        }
        if (slab_used[i] == 0xFFFFFFFFu) continue;
        const unsigned bit = static_cast<unsigned>(__builtin_ctz(~slab_used[i]));
        slab_used[i] |= 1u << bit;
        slab_lock.clear(std::memory_order_release);
        *index = static_cast<std::uint32_t>(i * SwapUnits + bit);
        slab_units.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    std::int64_t physical = -1;
    if (below != UnitSlabs || empty == UnitSlabs ||
        (eden_direct_low(SparseSlot, SparseSlot, 12, &physical) != 0 && !UnpackBlock(&physical) && !ReserveBlock(&physical))) {
        slab_lock.clear(std::memory_order_release);
        return false;
    }
    if (!MapSlot(slab_base + empty * SparseSlot, PROT_READ | PROT_WRITE, physical)) {
        slab_lock.clear(std::memory_order_release);
        (void)sceKernelReleaseDirectMemory(physical, SparseSlot);
        return false;
    }
    slab_physical[empty] = physical;
    slab_used[empty] = 1;
    slab_lock.clear(std::memory_order_release);
    *index = static_cast<std::uint32_t>(empty * SwapUnits);
    slab_held.fetch_add(SparseSlot, std::memory_order_relaxed);
    slab_units.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// A unit of memory goes back (it is mapped at no address any more). A slab with none taken goes back
// to the pool. Returns whether one did.
bool UnitGive(std::uint32_t index) noexcept {
    const std::size_t slab = index / SwapUnits;
    std::int64_t gone = -1;
    Spin(slab_lock);
    slab_used[slab] &= ~(1u << (index % SwapUnits));
    slab_owner[index] = 0;
    // (Its view first: memory that went back must not stay in reach.)
    if (slab_used[slab] == 0 && MapSlot(slab_base + slab * SparseSlot, PROT_NONE, zero_block))
        gone = std::exchange(slab_physical[slab], -1);
    slab_lock.clear(std::memory_order_release);
    slab_units.fetch_sub(1, std::memory_order_relaxed);
    if (gone < 0) return false;
    if (sceKernelReleaseDirectMemory(gone, SparseSlot) != 0) std::abort();
    slab_held.fetch_sub(SparseSlot, std::memory_order_relaxed);
    return true;
}
bool MapUnit(std::uintptr_t at, int protection, std::int64_t physical) noexcept {
    void* address = reinterpret_cast<void*>(at);
    return sceKernelMapDirectMemory(&address, SwapUnit, protection, MAP_FIXED, physical, FinePage) == 0 &&
           address == reinterpret_cast<void*>(at);
}
#endif

#ifdef PS5_NATIVE
// ---- (EglantinePS5) EDEN_CRAM_PIN_UNITS: a pinned slot in units (see "Pinned units") ----
std::size_t UnitsFree() noexcept { // of the slabs there are
    const std::size_t all = slab_held.load(std::memory_order_relaxed) / SwapUnit, used = slab_units.load(std::memory_order_relaxed);
    return all > used ? all - used : 0;
}
// 32 free units mapped side by side as block `index` of the packed store (pack_mutex held). 64 stay free, for units that come back.
bool StoreFromUnits(std::size_t index) noexcept {
    if (UnitsFree() < 64 + SwapUnits) return false;
    std::uint32_t* const units = store_unit[index];
    std::size_t got = 0;
    while (got < SwapUnits && UnitTake(&units[got], UnitSlabs - 1)) ++got; // (no new slab)
    bool ok = got == SwapUnits;
    for (std::size_t u = 0; u < SwapUnits && ok; ++u)
        ok = MapUnit(store_base + index * StoreBlock + u * SwapUnit, PROT_READ | PROT_WRITE, UnitPhysical(units[u]));
    if (!ok) {
        if (got == SwapUnits && !MapSlot(store_base + index * StoreBlock, PROT_NONE, zero_block)) std::abort();
        while (got-- > 0) (void)UnitGive(units[got]);
        return false;
    }
    store_in_units[index] = true;
    store_units_held.fetch_add(StoreBlock, std::memory_order_relaxed);
    return true;
}
void StoreUnitsBack(std::size_t index) noexcept { // (the block is mapped nowhere any more)
    for (std::size_t u = 0; u < SwapUnits; ++u) (void)UnitGive(store_unit[index][u]);
    store_in_units[index] = false;
    store_units_held.fetch_sub(StoreBlock, std::memory_order_relaxed);
}
// Own and pinned -> a slot in units, all 32 with their memory: its block becomes a slab, and its mappings stay as they are (the slot is
// locked; pack_mutex held). False: no slab entry left, or no mapping for its view.
bool PinDonate(SparseRange& range, std::size_t slot) noexcept {
    const std::int64_t physical = range.physical[slot];
    Spin(slab_lock);
    std::size_t slab = 0;
    while (slab < UnitSlabs && slab_physical[slab] >= 0) ++slab;
    if (slab == UnitSlabs || !MapSlot(slab_base + slab * SparseSlot, PROT_READ | PROT_WRITE, physical)) {
        slab_lock.clear(std::memory_order_release);
        return false;
    }
    slab_physical[slab] = physical;
    slab_used[slab] = 0xFFFFFFFFu;
    for (std::size_t u = 0; u < SwapUnits; ++u) {
        const auto index = static_cast<std::uint32_t>(slab * SwapUnits + u);
        slab_owner[index] = static_cast<std::uint32_t>(slot * SwapUnits + u + 1);
        swap_units[slot * SwapUnits + u] = UnitHere | index;
        unit_bytes[slot * SwapUnits + u] = 0;
    }
    slab_lock.clear(std::memory_order_release);
    slab_held.fetch_add(SparseSlot, std::memory_order_relaxed);
    slab_units.fetch_add(SwapUnits, std::memory_order_relaxed);
    unit_slots[slot] = {0xFFFFFFFFu, 0, 0, 0};
    packed_slots.load(std::memory_order_acquire)[slot] = {nullptr, 0, 0, 0, true};
    packed_count.fetch_add(1, std::memory_order_relaxed);
    range.physical[slot] = -1;
    return true;
}
// A unit without memory of its own reads as zeroes from now on (the slot is locked).
void UnitToZero(std::size_t slot, std::size_t unit) noexcept {
    PackedSlot& packed = packed_slots.load(std::memory_order_acquire)[slot];
    UnitSlot& state = unit_slots[slot];
    std::uint32_t& record = swap_units[slot * SwapUnits + unit];
    if (record != UnitZero && (record & UnitPacked)) {
        state.dead += unit_bytes[slot * SwapUnits + unit];
        if (packed.data != nullptr && state.dead >= packed.size) {
            packed_bytes.fetch_sub(packed.size, std::memory_order_relaxed);
            StoreRelease(packed.data, packed.size);
            packed.data = nullptr;
            packed.size = 0;
            state.dead = 0;
        }
    }
    unit_bytes[slot * SwapUnits + unit] = 0;
    record = UnitZero;
}
// A slot in units with a pin: its units are at places of their own, and the window shows those it has (AliasGuestSlot, AliasGuestPages).
bool PinnedUnits(std::size_t slot, std::uint8_t state) noexcept {
    const PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    return state == SlotPacked && PinLevel() != 0 && table != nullptr && table[slot].units && SlotPinned(slot);
}
// Unit `unit` of such a slot: where its memory is, or the zero block's (*zero) for a unit of zeroes; -1: it has to be brought back first.
std::int64_t PinnedUnitAt(std::size_t slot, std::size_t unit, bool* zero) noexcept {
    const std::uint32_t record = swap_units[slot * SwapUnits + unit];
    *zero = record == UnitZero;
    if (*zero) return zero_block + static_cast<std::int64_t>(unit * SwapUnit);
    return (unit_slots[slot].here >> unit & 1) != 0 ? UnitPhysical(record & UnitIndex) : -1;
}
// All of such a slot at `at` of the window: its units, those of zeroes from the zero block (read-only), nothing where a unit is away.
bool PinMapUnits(std::uintptr_t at, std::size_t slot, bool writable) noexcept {
    for (std::size_t first = 0; first < SwapUnits;) {
        bool zero = false;
        const std::int64_t physical = PinnedUnitAt(slot, first, &zero);
        std::size_t end = first + 1;
        for (bool also = false; end < SwapUnits; ++end) {
            const std::int64_t next = PinnedUnitAt(slot, end, &also);
            if (also != zero || (physical < 0 ? next >= 0 : next != physical + static_cast<std::int64_t>((end - first) * SwapUnit))) break;
        }
        const std::size_t bytes = (end - first) * SwapUnit;
        void* const want = reinterpret_cast<void*>(at + first * SwapUnit);
        void* address = want;
        if (zero) unit_slots[slot].window_zero |= PinUnitMask(first * SwapUnit, bytes);
        if (physical < 0) {
            VoidWindowRegion(at + first * SwapUnit, bytes);
        } else if (sceKernelMapDirectMemory(&address, bytes, writable && !zero ? PROT_READ | PROT_WRITE : PROT_READ, MAP_FIXED, physical, FinePage) != 0 ||
                   address != want) {
            VoidWindowRegion(at);
            return false;
        }
        first = end;
    }
    return true;
}
// One unit of such a slot at its place in a window region that shows the whole slot (at `at`). Slot locked.
bool PinMapUnit(std::uintptr_t at, std::size_t slot, std::size_t unit, bool writable) noexcept {
    bool zero = false;
    const std::int64_t physical = PinnedUnitAt(slot, unit, &zero);
    if (physical < 0) return false;
    if (zero) unit_slots[slot].window_zero |= 1u << unit;
    void* const want = reinterpret_cast<void*>(at + unit * SwapUnit);
    void* address = want;
    return sceKernelMapDirectMemory(&address, SwapUnit, writable && !zero ? PROT_READ | PROT_WRITE : PROT_READ, MAP_FIXED, physical, FinePage) == 0 &&
           address == want;
}
#endif

