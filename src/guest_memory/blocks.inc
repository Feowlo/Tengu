// SPDX-License-Identifier: GPL-3.0-or-later
// blocks.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Blocks of 2 MiB: the reserve for when the pool says no, blocks that slots share; the packed store's memory; which slots are pinned, by unit.
// Owns: the reserve (reserve_lock), the shared blocks' counts (shared_lock), the packed store (StoreAlloc, StoreRelease), the pins' marks, GpuKeepsSlot.
// Lock: the two spin locks; the packed store is laid out with pack_mutex held, a slot's marks with the slot locked.
// Called by: the parts after this one; guest views (views.inc) set the pins.

// ---- Blocks: the pool, a reserve for when the pool says no, and shared blocks' references ----
//
// The reserve is the guest's headroom in the pool, held as blocks of its own: 1 GiB that a game's
// writes take when the pool has no block left. It used to be 32 MiB here, plus 1 GiB that the
// graphics caches only counted as taken (headless/performance.cpp): that 1 GiB stayed in the pool,
// where Eden's heap, the driver and the caches themselves could take it, and where 2 MiB blocks
// could no longer be cut from what was left. An open-world game's writes found no block four
// times with the pool's largest free block at 1 or 2 MiB. Held here, nothing else can take it or
// cut it up; the caches see the pool as it is, less what is not held yet, and evict as soon as a
// burst of writes has used half of it (performance.h ViewOfPool). It is topped up every 100 ms
// (ReserveKeeper) and given back with the guest's memory when the session ends.
constexpr std::size_t ReserveBlocks = 256;      // 512 MiB (diagnostic62 shared-pool test)
constexpr std::size_t ReserveAtStart = 16;      // taken as the service starts; the keeper takes the rest
std::int64_t reserve[ReserveBlocks];
bool PackEnabled() noexcept; // packing (below)
// The reserve kept, in blocks: EDEN_CRAM_RESERVE_MIB (up to 512), else 128 MiB while packing runs
// (packing gives blocks back when the pool is short; a racing game used none of the 512 MiB), else 512 MiB.
// (EglantinePS5, e124268/77763f5) Read each time: a game's own default is set when it launches
// (headless/main.cpp), after the service has started for the first guest range.
std::size_t ReserveTarget() noexcept {
    const char* value = std::getenv("EDEN_CRAM_RESERVE_MIB");
    const std::size_t mib = value != nullptr ? std::strtoull(value, nullptr, 10) : PackEnabled() ? 128 : 512;
    return std::max<std::size_t>(1, std::min(ReserveBlocks, mib / (SparseSlot >> 20)));
}
std::atomic<std::size_t> reserve_count{0};
std::atomic_flag reserve_lock = ATOMIC_FLAG_INIT;
constexpr std::size_t SharedBlocks = 4096;
std::int64_t shared_block[SharedBlocks];
int shared_refs[SharedBlocks];
std::atomic_flag shared_lock = ATOMIC_FLAG_INIT;

void Spin(std::atomic_flag& flag) noexcept {
    for (unsigned turns = 0; flag.test_and_set(std::memory_order_acquire);) WaitTurn(turns);
}

// ---- Packed slots: an Own slot unwritten for a while, LZ4-compressed while the pool is short ----
// The slot maps the zero block with no access and its block goes back; the next access of any
// kind faults, and the fault handler gives it a block and unpacks it there (UnpackSlot). Packed
// data lives in the heap. A buffer the fault handler is done with is freed by the scanner (no
// free in a signal handler): it goes on a list through its first word.
struct PackedSlot {
    void* data = nullptr;       // in the packed store (memory); null when the data is in the swap store
    std::uint32_t size = 0;     // bytes in the packed store
    std::uint32_t swap = 0;     // not 0: the swap store has the slot's bytes (its units' slots are in swap_units)
    std::uint64_t hash = 0;     // swap store only: FullHash of the slot's 2 MiB, checked when read back
    bool units = false;         // the slot is in 64 KiB units ("Units"): data is its packed units' piece, and
                                // swap_units says where each unit is
};
std::atomic<PackedSlot*> packed_slots{nullptr}; // per slot of the guest's range, made by the scanner
// Diagnostic (EDEN_CRAM_PACK_KEEP=1): a packed slot keeps its block, and the unpack compares what it
// unpacked with it. A difference means the slot's data changed while it was packed (written through a
// mapping other than the slot's own). Saves no memory: for finding what packing breaks.
bool PackKeep() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_PACK_KEEP");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}
std::int64_t* pack_kept = nullptr; // per slot: the block a packed slot kept, -1 none
// Pages of each slot the GPU's caches hold (eden_guest_gpu_cached, from the core's device memory
// manager): such a slot is not packed. With packing, a racing game's emulated GPU read impossible
// draw arguments (1.8-2.9 billion indices) and the GPU hung, only in sessions where the GPU thread
// itself touched packed slots; the slots' data came back intact, so what the GPU reads through its
// caches and their ordering must not meet a packed slot. That left a racing game ~86 MiB to pack (it maps
// nearly all its memory for the GPU), and it still ran out; the impossible draws come without
// packing too. So such slots are packed by default; EDEN_CRAM_PACK_GPU=0 keeps them out.
std::atomic<std::atomic<std::int32_t>*> gpu_cached_table{nullptr};
std::size_t gpu_cached_slots = 0;
std::atomic<std::uint64_t> pack_gpu_skips{0}, pack_gpu_marked{0};
// Slots a GPU thread (the command reader "GPU", or "GPUBack") ever had to unpack: never packed again.
// The caches' count misses what the command reader reads (command lists, draw arguments), and one
// such unpack was enough for impossible draws.
std::atomic<std::uint8_t>* gpu_touched = nullptr;
// (EglantinePS5, 0db6014/5c4a499/ca5cc69/cde45a0.) Whether the slot must keep its access: it holds
// pages DeviceMemoryManager maps for the GPU, which never go no-access or unmapped (Idle, packed,
// in units): a GPU read there is a GPU page fault and the PS5 ends the process with no signal.
// EDEN_CRAM_KEEP_GPU_MAPPED=0 lets them go like any other slot (an adventure game sets it: its kills
// were later traced to the driver's trim, headless/main.cpp). EDEN_CRAM_PACK_GPU=0 also keeps the
// slots a GPU thread had to unpack (gpu_touched). Checked again under the slot's lock by whatever
// takes the access; eden_guest_gpu_cached takes the lock once before it reads the page.
// ---- Pinned slots (GuestViewMap below: the NVN direct renderer's views of memory pools) ----
// The console's GPU reads and writes a pinned slot's block through a second mapping of it, at any
// time and with no fault the service could take. Such a slot stays Own on the same block: it is
// not scanned for zeroes, made Fine, shared, made Idle or packed, and a guest free zeroes it in
// place. Counted per slot (views may overlap), changed under the slot's lock.
std::atomic<std::atomic<std::uint32_t>*> view_pins{nullptr};
std::size_t view_pin_slots = 0;
bool SlotPinned(std::size_t slot) noexcept {
    auto* const pins = view_pins.load(std::memory_order_acquire);
    return pins != nullptr && slot < view_pin_slots && pins[slot].load(std::memory_order_acquire) != 0;
}
std::atomic<std::uint64_t> pinned_frees{0};
// ---- (EglantinePS5) Pinned units: what of the pinned slots no view shows ----
// A slot is pinned whole when a view shows 16 KiB of it. With EDEN_CRAM_PIN_CHECK=1 the views are counted by 64 KiB unit too (PinShown,
// under the slot's lock, before a view is mapped and after it is gone), and units no view shows that are zero, or unwritten for a minute, are
// marked: what a pass that frees them would take. Nothing is freed. A marked unit keeps its memory but the CPU cannot reach it, neither at
// the backing nor through the fastmem window, so whatever wants it is seen: a read or a write faults (HandleGuestWriteFault), a new view asks
// for it (PinSlot), the service's own code takes the slot whole (LockSlot). It is unmarked then. What nobody sees, a write by the GPU or a
// mapping that is not known here, is found by the unit's hash, compared while it is marked and when the mark ends.
struct PinUnit {
    std::atomic<std::uint32_t> shown{0}; // pieces of views and of alias regions over it
    std::uint32_t hash = 0;              // of its bytes at the look before (PinZero: zeroes; 0: not looked at)
    std::uint32_t since = 0;             // ColdNow() when it was first found so
    std::uint32_t marked = 0;            // ColdNow() when it was marked; EDEN_CRAM_PIN_UNITS: when it gave its memory up (24 bits), and how often it was back soon (PinNoteBack)
    std::uint32_t poor = 0;              // it did not pack: as long as its hash stays, not tried again before this ColdNow() (0: may be tried)
};
struct PinTable {
    std::unique_ptr<PinUnit[]> units;
    std::unique_ptr<std::atomic<std::uint32_t>[]> marks; // per slot: its marked units (changed under the slot's lock)
};
std::atomic<PinTable*> pin_table{nullptr};
bool PinCheck() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_PIN_CHECK");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}
// EDEN_CRAM_PIN_UNITS (default 0: off, a pinned slot keeps its block whole; 1: units of zeroes; 2: also units unwritten for a minute that
// zstd brings to three quarters or less; 3: also ColdToUnits) gives their memory up. A pinned slot with units to give becomes a slot in units (Packed; "Units"
// below) with its pin: its block becomes a slab of the unit memory, with nothing copied or mapped anew, so what the views show stays where
// the GPU has it. The units given up are free units of that slab. They go to the units of other slots and, 32 at a time, to the packed store
// (StoreAlloc), whose blocks of the pool go back for it. A touch brings one unit back (UnitBack), a new view the units it shows (PinSlot),
// maybe on other memory: a view of such a slot is mapped unit by unit (MapPinned). While it is pinned the slot is never made whole, and a unit
// a view shows never moves. Its last view gone, it is a slot in units as any other. Off while EDEN_CRAM_PIN_CHECK=1.
// What the three switches are when they are not set (EDEN_CRAM_PIN_UNITS, EDEN_CRAM_SETTLE_MIB, EDEN_CRAM_STORE_TIGHT).
constexpr unsigned PinLevelDefault = 2;
constexpr std::size_t SettleDefaultMib = 16384; // (no cap: free units and idle slots are what limits it)
constexpr std::size_t StoreTightDefault = 1;
unsigned PinLevel() noexcept {
    static const unsigned level = [] {
        const char* value = std::getenv("EDEN_CRAM_PIN_UNITS");
        if (PinCheck()) return 0u;
        if (value == nullptr || *value == 0) return PinLevelDefault;
        return value[0] < '1' || value[0] > '3' ? 0u : static_cast<unsigned>(value[0] - '0');
    }();
    return level;
}
// (EglantinePS5) EDEN_CRAM_PIN_QUIET (default 1; 0 = as before): a unit of a pinned slot that gets its memory back leaves the fastmem window's
// view of the slot's other units alone. Each used to void every window region of the slot, and every 16 KiB the game still used
// there faulted again, one fault each: an adventure game's area load brings ~17,500 units back, with 172,000 to 176,000 faults in 22 s (runs 392w, run 392f,
// run 393; without EDEN_CRAM_PIN_UNITS, run 387, run 390, run 391c and run 392c: 44,000 to 49,000). Only what the window shows of the unit itself has to change, and it shows nothing
// of a unit without memory, but for one of zeroes (the zero block, read-only: UnitSlot::window_zero, voided as before). Also: a cold unit
// that did not pack is left alone for 5 minutes while its bytes stay as they are (each try voids the slot's window regions).
bool PinQuiet() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_PIN_QUIET");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
// (EglantinePS5) EDEN_CRAM_BACK_RUN=<n> (default 3, at most 15; 0 = one unit a fault, as before): a fault that wants the unit after the one its slot got back
// last, within a second or so, brings up to n packed units after it back too: one fault for n + 1 units of a stream. Only into units free in
// the slabs there are (no block of the pool), 8 of them left for faults, and never from the swap store.
std::size_t BackRun() noexcept {
    static const std::size_t run = [] {
        const char* value = std::getenv("EDEN_CRAM_BACK_RUN");
        const long n = value != nullptr ? std::strtol(value, nullptr, 10) : 3;
        return static_cast<std::size_t>(n < 0 ? 0 : n > 15 ? 15 : n);
    }();
    return run;
}
// (measurement: eden_guest_unit_counts) Units that came back into pinned slots, those of them that voided the slot's window regions, units brought back
// beside the one a fault asked for; looks at a pinned slot that voided its regions to free units, those of them that freed none.
std::atomic<std::uint64_t> pin_backs{0}, pin_back_voids{0}, pin_back_next{0}, pin_free_looks{0}, pin_free_none{0};
// (EglantinePS5) EDEN_CRAM_PIN_HOLD (default 1; 0 = as before): a unit of a pinned slot that is wanted again within 30 s of giving its memory up is left
// alone for two minutes, twice as long each time it happens again (32 minutes at most), while its bytes stay as they are. "Unwritten for 60 s"
// does not say unread: what the game only reads, every frame, was packed at each look and unpacked by a fault of the next frame
// (run 413c: 52,547 units given up, 14,768 of them without memory at the end; each time zstd both ways and four faults or more).
bool PinHold() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_PIN_HOLD");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
std::atomic<std::uint64_t> pin_back_soon{0}, pin_ahead_none{0}; // units back within 30 s; slots not touched, as nothing packed
constexpr std::uint32_t PinGivenMask = 0xFFFFFF;
// A unit without memory got it back at `now` (ColdNow). The slot is locked.
[[maybe_unused]] void PinNoteBack(std::size_t slot, std::size_t unit, std::uint32_t now) noexcept {
    PinTable* const table = pin_table.load(std::memory_order_acquire);
    if (table == nullptr) return;
    PinUnit& each = table->units[slot * 32 + unit];
    const std::uint32_t given = each.marked & PinGivenMask;
    if (given == 0) return;
    if (PinHold()) each.since = now; // (still for a minute from now on, not since before it went: it went again at the very next look)
    std::uint32_t soon = each.marked >> 24;
    if (((now - given) & PinGivenMask) <= 30) {
        soon = std::min<std::uint32_t>(soon + 1, 5);
        if (PinHold()) each.poor = now + (60u << soon);
        pin_back_soon.fetch_add(1, std::memory_order_relaxed);
    } else if (soon != 0) {
        --soon;
    }
    each.marked = soon << 24;
}
std::uint32_t PinMarked(std::size_t slot) noexcept {
    const PinTable* const table = pin_table.load(std::memory_order_acquire);
    return table != nullptr ? table->marks[slot].load(std::memory_order_relaxed) : 0;
}
// The units of a slot that [within, within + bytes) of it touches.
constexpr std::uint32_t PinUnitMask(std::size_t within, std::size_t bytes) noexcept {
    constexpr std::size_t Unit = std::size_t{64} << 10;
    if (bytes == 0) return 0;
    const std::size_t first = within / Unit, last = (within + bytes - 1) / Unit;
    return static_cast<std::uint32_t>(((std::uint64_t{1} << (last - first + 1)) - 1) << first);
}
enum PinBack : unsigned { PinRead, PinWrite, PinView, PinService, PinUnpinned, PinBacks };
std::uint32_t PinUnmark(SparseRange& range, std::size_t slot, std::uint32_t mask, PinBack why) noexcept;
// A guest free of a whole pinned slot (the slot is locked, and Own): its bytes are zeroed, as a
// returned slot reads, and it keeps its block.
void ZeroPinnedSlot(SparseRange& range, std::size_t slot) noexcept;
void SettleEnd(SparseRange& range, std::size_t slot) noexcept; // (EDEN_CRAM_SETTLE_MIB: a settled slot freed whole is an ordinary one again)
bool GpuKeepsSlot(std::size_t slot) noexcept {
    if (SlotPinned(slot)) return true;
    static const bool pack_gpu = [] {
        const char* value = std::getenv("EDEN_CRAM_PACK_GPU");
        return value == nullptr || value[0] != '0';
    }();
    if (slot >= gpu_cached_slots) return false;
    if (auto* table = gpu_cached_table.load(std::memory_order_acquire);
        table != nullptr && table[slot].load(std::memory_order_acquire) > 0) {
        // (Read each time, like ReserveTarget: an adventure game sets it when it launches.)
        // EDEN_CRAM_PACK_GPU=0 keeps them too, as it did before.
        // Not kept by default any more (EDEN_CRAM_KEEP_GPU_MAPPED=1 keeps them): a racing game maps
        // nearly all its memory for the GPU, so keeping them left its races ~1.5 GiB over a standard
        // PS5's pool, and with them packable its guest held 3.8 GiB against 5.4-5.8 in a 200 s run.
        const char* value = std::getenv("EDEN_CRAM_KEEP_GPU_MAPPED");
        if (!pack_gpu || (value != nullptr && value[0] != '0')) return true;
    }
    return !pack_gpu && gpu_touched != nullptr && gpu_touched[slot].load(std::memory_order_acquire) != 0;
}
// Diagnostic: which threads touched packed slots (unpacks by thread name, 16 names at most).
struct Unpacker {
    char name[64]; // (as long as the name CountUnpacker copies into it)
    std::atomic<std::uint32_t> count;
};
Unpacker unpackers[16];
std::atomic_flag unpackers_lock = ATOMIC_FLAG_INIT;
void CountUnpacker(std::size_t slot) noexcept;
std::atomic<std::uint64_t> pack_keep_compared{0}, pack_keep_differed{0};
std::atomic<std::uint64_t> packed_count{0}, packed_bytes{0}, packs{0}, unpacks{0}, pack_skips{0};

// The packed store: packed data lives in 2 MiB blocks of direct memory of its own, filled one after
// another, outside Eden's heap. Packing then takes no heap memory, so it can run where the heap
// itself found no memory (eden_memory_recover_try), and leaves no slack in the heap. A block whose
// data all went back is given back by the scanner (StoreReclaim). When the pool has no block for
// it, the slot being packed gives its own. Taken and filled under pack_mutex; StoreRelease (the
// fault handler) only counts.
constexpr std::size_t StoreBlock = SparseSlot, StoreBlocks = 2048; // up to 4 GiB of packed data
std::uintptr_t store_base = 0;
std::int64_t store_physical[StoreBlocks];
std::uint32_t store_used[StoreBlocks];
std::atomic<std::uint32_t> store_live[StoreBlocks];
std::size_t store_current = StoreBlocks;
std::atomic<std::size_t> store_held{0};

#ifdef PS5_NATIVE
// (EglantinePS5, EDEN_CRAM_PIN_UNITS) Blocks of the store made of 32 free units of the slabs (StoreFromUnits, with the slabs below) rather
// than a block of the pool; not in store_held, their memory is the slabs'.
bool store_in_units[StoreBlocks];
std::uint32_t store_unit[StoreBlocks][32];
std::atomic<std::size_t> store_units_held{0};
bool StoreFromUnits(std::size_t index) noexcept;
void StoreUnitsBack(std::size_t index) noexcept;
bool StoreStart() noexcept {
    if (store_base != 0) return true;
    void* address = reinterpret_cast<void*>(cpu_mapping_hint);
    if (sceKernelReserveVirtualRange(&address, StoreBlock * StoreBlocks, 0, StoreBlock) != 0) return false;
    store_base = reinterpret_cast<std::uintptr_t>(address);
    for (std::size_t i = 0; i < StoreBlocks; ++i) store_physical[i] = -1;
    return true;
}
// Room for `size` bytes (pack_mutex held). *donate: a block the caller gives up if the pool has
// none (-1 afterwards when it was taken).
void* StoreAlloc(std::size_t size, std::int64_t* donate) noexcept {
    if (store_current < StoreBlocks && store_used[store_current] + size <= StoreBlock) {
        void* at = reinterpret_cast<void*>(store_base + store_current * StoreBlock + store_used[store_current]);
        store_used[store_current] += static_cast<std::uint32_t>(size);
        store_live[store_current].fetch_add(static_cast<std::uint32_t>(size), std::memory_order_relaxed);
        return at;
    }
    std::size_t index = 0;
    while (index < StoreBlocks && store_physical[index] >= 0) ++index;
    if (index == StoreBlocks) return nullptr;
    if (PinLevel() != 0 && StoreFromUnits(index)) {
        store_physical[index] = 0; // (taken; the units are in store_unit)
        store_used[index] = static_cast<std::uint32_t>(size);
        store_live[index].store(static_cast<std::uint32_t>(size), std::memory_order_relaxed);
        store_current = index;
        return reinterpret_cast<void*>(store_base + index * StoreBlock);
    }
    std::int64_t physical = -1;
    if (eden_direct_low(StoreBlock, StoreBlock, 12, &physical) != 0) {
        if (donate == nullptr || *donate < 0) return nullptr;
        physical = std::exchange(*donate, -1);
    }
    if (!MapSlot(store_base + index * StoreBlock, PROT_READ | PROT_WRITE, physical)) {
        if (donate != nullptr && *donate < 0) *donate = physical;
        else (void)sceKernelReleaseDirectMemory(physical, StoreBlock);
        return nullptr;
    }
    store_physical[index] = physical;
    store_used[index] = static_cast<std::uint32_t>(size);
    store_live[index].store(static_cast<std::uint32_t>(size), std::memory_order_relaxed);
    store_current = index;
    store_held.fetch_add(StoreBlock, std::memory_order_relaxed);
    return reinterpret_cast<void*>(store_base + index * StoreBlock);
}
// Blocks whose data all went back (pack_mutex held).
void StoreReclaim() noexcept {
    // Nothing before the store has started: its tables are not set up (zero is not "no block"),
    // and mapping at store_base 0 would land on the app's own code (the self-test's range goes
    // back through here at start).
    if (store_base == 0) return;
    for (std::size_t i = 0; i < StoreBlocks; ++i) {
        if (store_physical[i] < 0 || i == store_current || store_live[i].load(std::memory_order_acquire) != 0) continue;
        if (!MapSlot(store_base + i * StoreBlock, PROT_NONE, zero_block)) continue;
        if (store_in_units[i]) {
            StoreUnitsBack(i);
            store_physical[i] = -1;
            continue;
        }
        if (sceKernelReleaseDirectMemory(store_physical[i], StoreBlock) != 0) std::abort();
        store_physical[i] = -1;
        store_held.fetch_sub(StoreBlock, std::memory_order_relaxed);
    }
}
#endif
std::uint64_t StoreMoved() noexcept; // what StoreCompact moved so far (below)
void StoreRelease(void* data, std::uint32_t size) noexcept {
    const std::size_t index = (reinterpret_cast<std::uintptr_t>(data) - store_base) / StoreBlock;
    store_live[index].fetch_sub(size, std::memory_order_release);
}
