// SPDX-License-Identifier: GPL-3.0-or-later
// views.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// Views of the guest's memory for the renderer: GuestViewMap pins the slots under a view; alias regions for virtual pools (GuestAlias*).
// Owns: guest_views, the arena the small views lie in, alias_regions and alias_pieces.
// Lock: guest_views_mutex, view_arena_mutex, alias_mutex: one each; then the slot's.
// Called by: host_memory.cpp (MapBackingView, ReserveAliasRegion), for the NVN direct renderer.

// ---- Pinned views of the guest's memory (HostMemory::MapBackingView) ----
//
// The NVN direct renderer gives the console's GPU the game's memory pools themselves: a pool's
// pages are mapped once more, read-write, at a range of their own (never protected, unlike the
// backing and the window), and the driver's host-pointer import gives that range GPU access
// (sceKernelMprotect with the GPU bits: the GPU uses the CPU's addresses). The slots behind a view
// are pinned (SlotPinned above) from before they are mapped until after the view is gone.
namespace {
#ifndef PS5_NATIVE
void SettleEnd(SparseRange&, std::size_t) noexcept {}
#endif
void ZeroPinnedSlot(SparseRange& range, std::size_t slot) noexcept {
#ifdef PS5_NATIVE
    if (PinnedUnits(slot, SlotState(range, slot))) { // (EDEN_CRAM_PIN_UNITS: a unit without memory stays without)
        for (std::size_t u = 0; u < SwapUnits; ++u) {
            if (unit_slots[slot].here >> u & 1) std::memset(reinterpret_cast<void*>(SlotAddress(range, slot) + u * SwapUnit), 0, SwapUnit);
            else UnitToZero(slot, u);
        }
        DropSlotAliases(range, slot);
        pinned_frees.fetch_add(1, std::memory_order_relaxed);
        return;
    }
#endif
    std::memset(reinterpret_cast<void*>(SlotAddress(range, slot)), 0, SparseSlot);
    pinned_frees.fetch_add(1, std::memory_order_relaxed);
}
#ifdef PS5_NATIVE
std::atomic<std::uint32_t>* ViewPins(SparseRange& range) noexcept {
    auto* pins = view_pins.load(std::memory_order_acquire);
    if (pins != nullptr) return pins;
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    auto* made = new (std::nothrow) std::atomic<std::uint32_t>[slots]();
    if (made == nullptr) return nullptr;
    if ((PinCheck() || PinLevel() != 0) && pin_table.load(std::memory_order_acquire) == nullptr) { // (before the first pin: every view is counted)
        auto* table = new (std::nothrow) PinTable;
        if (table != nullptr) {
            table->units.reset(new (std::nothrow) PinUnit[slots * SwapUnits]);
            table->marks.reset(new (std::nothrow) std::atomic<std::uint32_t>[slots]());
        }
        PinTable* none = nullptr;
        if (table == nullptr || !table->units || !table->marks || !pin_table.compare_exchange_strong(none, table, std::memory_order_acq_rel)) delete table;
    }
    view_pin_slots = slots; // (the same count from every thread)
    if (view_pins.compare_exchange_strong(pins, made, std::memory_order_acq_rel)) return made;
    delete[] made;
    return pins;
}
// The slot at `backing` as an Own slot that stays one: its block, or -1 when the pool has none to
// give after a while. Promotion and pin in one hold of the slot's lock.
// Without `pin`: only made Own (from a fault handler too: nothing is allocated).
// (EglantinePS5) [within, within + bytes) of the slot is what the view shows, or without `pin` what is wanted (EDEN_CRAM_PIN_CHECK,
// EDEN_CRAM_PIN_UNITS). PinnedInUnits: the slot is in units, and each of these has memory of its own (MapPinned).
constexpr std::int64_t PinnedInUnits = INT64_MAX;
std::int64_t PinSlot(SparseRange& range, std::size_t slot, bool pin = true, std::size_t within = 0, std::size_t bytes = SparseSlot) noexcept {
    auto* const pins = pin ? ViewPins(range) : nullptr;
    if (pin && (pins == nullptr || slot >= view_pin_slots)) return -1;
    for (int attempt = 0; attempt < 100; ++attempt) {
        LockSlotRaw(range, slot);
        std::uint8_t state = SlotState(range, slot);
        if (PinnedUnits(slot, state)) {
            bool have = true;
            for (std::uint32_t mask = PinUnitMask(within, bytes) & ~unit_slots[slot].here; mask != 0 && have; mask &= mask - 1) {
                bool read_only = false;
                std::uint8_t to = state; // (stays Packed: the slot is pinned)
                have = UnitBack(range, slot, SlotAddress(range, slot) + static_cast<std::size_t>(__builtin_ctz(mask)) * SwapUnit, true, &to, &read_only);
                if (have) pin_view_backs.fetch_add(1, std::memory_order_relaxed);
            }
            if (have && pin) {
                pins[slot].fetch_add(1, std::memory_order_acq_rel);
                PinShown(slot, within, bytes, 1);
            }
            UnlockSlot(range, slot, state);
            if (have) return PinnedInUnits;
            if (eden_memory_recover_try(8 * SparseSlot) == 0) {
                const timespec pause{0, 20'000'000};
                nanosleep(&pause, nullptr);
            }
            continue;
        }
        if (state == SlotHoled) { // the units the view shows, or the one wanted (GuestSlotOwn)
            const std::uint32_t left = PinUnmark(range, slot, PinUnitMask(within, bytes), pin ? PinView : PinService);
            if (left != 0) {
                if (pin) {
                    pins[slot].fetch_add(1, std::memory_order_acq_rel);
                    PinShown(slot, within, bytes, 1);
                }
                const std::int64_t physical = range.physical[slot];
                UnlockSlot(range, slot, SlotHoled);
                return physical;
            }
            state = SlotOwn;
        }
        std::uint8_t to = SlotOwn;
        const bool ok = state == SlotOwn      ? true
                        : state == SlotZero   ? PromoteZero(range, slot)
                        : state == SlotFine   ? PromoteFine(range, slot)
                        : state == SlotShared ? PromoteShared(range, slot)
                        : state == SlotPacked ? UnpackSlot(range, slot, &to, true)
                                              : MakeDirty(range, slot); // Idle, Clean
        if (ok && to == SlotOwn) {
            if (pin) {
                pins[slot].fetch_add(1, std::memory_order_acq_rel);
                PinShown(slot, within, bytes, 1);
            }
            const std::int64_t physical = range.physical[slot];
            UnlockSlot(range, slot, SlotOwn);
            return physical;
        }
        UnlockSlot(range, slot, ok ? to : state);
        if (eden_memory_recover_try(8 * SparseSlot) == 0) {
            const timespec pause{0, 20'000'000};
            nanosleep(&pause, nullptr);
        }
    }
    return -1;
}
void UnpinSlot(SparseRange& range, std::size_t slot, std::size_t within, std::size_t bytes) noexcept {
    auto* const pins = view_pins.load(std::memory_order_acquire);
    if (pins == nullptr || slot >= view_pin_slots) return;
    LockSlotRaw(range, slot);
    if (pins[slot].load(std::memory_order_acquire) != 0) {
        pins[slot].fetch_sub(1, std::memory_order_acq_rel);
        PinShown(slot, within, bytes, -1);
    }
    std::uint8_t state = SlotState(range, slot);
    if (state == SlotHoled && !SlotPinned(slot)) (void)PinUnmark(range, slot, 0xFFFFFFFFu, PinUnpinned), state = SlotOwn;
    if (state == SlotPacked && !SlotPinned(slot)) DropSlotAliases(range, slot); // (EDEN_CRAM_PIN_UNITS: the window does not show a slot in units without a pin)
    UnlockSlot(range, slot, state);
}
// [within, within + bytes) of a pinned slot, whose block is at `physical` (PinSlot's answer), read-write at `at`. The slot is not locked: the
// units it shows are counted, and stay where they are.
bool MapPinned(std::uintptr_t at, std::size_t slot, std::size_t within, std::size_t bytes, std::int64_t physical, std::size_t alignment) noexcept {
    const auto map = [](std::uintptr_t to, std::size_t size, std::int64_t from, std::size_t align) {
        void* where = reinterpret_cast<void*>(to);
        return sceKernelMapDirectMemory(&where, size, PROT_READ | PROT_WRITE, MAP_FIXED, from, align) == 0 && where == reinterpret_cast<void*>(to);
    };
    if (physical != PinnedInUnits) return map(at, bytes, physical + static_cast<std::int64_t>(within), alignment);
    const auto place = [slot](std::size_t byte) { // (UnitBack or PinDonate wrote the record under the lock PinSlot held after it)
        return UnitPhysical(swap_units[slot * SwapUnits + byte / SwapUnit] & UnitIndex) + static_cast<std::int64_t>(byte % SwapUnit);
    };
    for (std::size_t done = 0; done < bytes;) {
        const std::int64_t from = place(within + done);
        std::size_t end = std::min(bytes, ((within + done) / SwapUnit + 1) * SwapUnit - within);
        while (end < bytes && place(within + end) == from + static_cast<std::int64_t>(end - done)) end = std::min(bytes, end + SwapUnit);
        if (!map(at + done, end - done, from, FinePage)) return false;
        done = end;
    }
    return true;
}
struct PinnedPiece {
    std::size_t slot, within, bytes;
};
struct GuestView {
    std::uintptr_t reserved = 0, view = 0;
    std::size_t span = 0, length = 0;
    bool packed = false; // in the shared view arena (ViewArenaTake), not a range of its own
    std::vector<PinnedPiece> slots;                             // pinned, one entry per pin
    std::vector<std::pair<std::uintptr_t, std::size_t>> shows;  // the backing it shows, with EDEN_MEM_ROOM=1 only
    std::vector<std::pair<std::int64_t, std::size_t>> fills;    // direct memory of the view's own
};
std::mutex guest_views_mutex;
std::vector<GuestView> guest_views;
std::atomic<std::uint64_t> views_made{0}, views_gone{0}, views_failed{0}, view_bytes{0}, view_fill_bytes{0};
// Small views share address space (EglantinePS5): each view in a range of its own cost a CPU page
// table at least, and a racing game's race made 3,600 of them; with the window's regions and
// the driver's mappings, the title's 16,384 page tables ran out. Views up to ViewArenaMax go into
// one reserved arena, 16 KiB apart, so the views of a 2 MiB stretch share its page table.
constexpr std::size_t ViewArenaBytes = std::size_t{16} << 30, ViewArenaMax = std::size_t{1} << 20;
std::mutex view_arena_mutex;
std::uintptr_t view_arena = 0;
std::map<std::uintptr_t, std::size_t> view_arena_free; // start -> bytes
std::uintptr_t ViewArenaTake(std::size_t bytes) noexcept {
    std::lock_guard lock{view_arena_mutex};
    if (view_arena == 0) {
        void* address = reinterpret_cast<void*>(cpu_mapping_hint);
        if (sceKernelReserveVirtualRange(&address, ViewArenaBytes, 0, SparseSlot) != 0) return 0;
        if (!cpu_mapping_range(address, ViewArenaBytes)) {
            (void)munmap(address, ViewArenaBytes);
            return 0;
        }
        view_arena = reinterpret_cast<std::uintptr_t>(address);
        view_arena_free[view_arena] = ViewArenaBytes;
    }
    for (auto it = view_arena_free.begin(); it != view_arena_free.end(); ++it) {
        if (it->second < bytes) continue;
        const std::uintptr_t at = it->first;
        const std::size_t left = it->second - bytes;
        view_arena_free.erase(it);
        if (left != 0) view_arena_free[at + bytes] = left;
        return at;
    }
    return 0;
}
// (EglantinePS5) EDEN_VM_HOLE_MERGE (default 1; 0 = as before): a mapping given back to a reservation inside a range
// of reservations (a view's place in the view arena, an alias region's piece) has the reservation take in the free
// address space beside it too, up to HoleMergeMax a side, so that the reserved entries there and it become one entry
// of the process's memory map. A reservation laid over a part of a reserved range stayed an entry of its own beside
// the reserved entries already there (the kernel does not appear to join them: soakprobe6, host_memory.cpp
// VoidMerge), so each view or piece that came and went could leave one more entry. EDEN_LIMITS' vm_apart counts
// the entries left apart that could have been one. The same one system call, over a longer range that holds nothing mapped besides.
constexpr std::size_t HoleMergeMax = std::size_t{64} << 20;
std::atomic<std::uint64_t> hole_merges{0};
bool HoleMerge() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_VM_HOLE_MERGE");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
void ViewArenaGiveLocked(std::uintptr_t at, std::size_t bytes) noexcept {
    auto next = view_arena_free.lower_bound(at);
    if (next != view_arena_free.end() && at + bytes == next->first) {
        bytes += next->second;
        next = view_arena_free.erase(next);
    }
    if (next != view_arena_free.begin()) {
        auto before = std::prev(next);
        if (before->first + before->second == at) {
            before->second += bytes;
            return;
        }
    }
    view_arena_free[at] = bytes;
}
// What was mapped at [at, at + bytes) goes back to a reservation (never left free: another mapping could land
// in it), then the place to the arena. With EDEN_VM_HOLE_MERGE the reservation also covers the free places beside
// it (nothing is mapped in a free place: a view is placed only once taken from the list), under the arena's lock
// so that none of them is taken meanwhile.
void ViewArenaGiveReserved(std::uintptr_t at, std::size_t bytes) noexcept {
    std::lock_guard lock{view_arena_mutex};
    std::uintptr_t lo = at, hi = at + bytes;
    if (HoleMerge()) {
        const auto next = view_arena_free.lower_bound(at);
        if (next != view_arena_free.end() && next->first == hi && next->second <= HoleMergeMax) hi += next->second;
        if (next != view_arena_free.begin()) {
            const auto before = std::prev(next);
            if (before->first + before->second == at && before->second <= HoleMergeMax) lo = before->first;
        }
    }
    if (ReserveOver(reinterpret_cast<void*>(lo), hi - lo, FinePage) != 1) std::abort();
    if (hi - lo != bytes) hole_merges.fetch_add(1, std::memory_order_relaxed);
    ViewArenaGiveLocked(at, bytes);
}
void DropView(SparseRange* range, GuestView& view) noexcept {
    if (view.packed) {
        ViewArenaGiveReserved(view.view, view.length);
    } else if (view.reserved != 0 && munmap(reinterpret_cast<void*>(view.reserved), view.span) != 0) std::abort();
    if (range != nullptr)
        for (const PinnedPiece& piece : view.slots) UnpinSlot(*range, piece.slot, piece.within, piece.bytes);
    for (const auto& [physical, bytes] : view.fills) (void)sceKernelReleaseDirectMemory(physical, bytes);
}
#endif
} // namespace

// The slot at `backing` given a block of its own, whatever it was (Zero, Shared, Fine, packed,
// Idle or Clean): for an access that cannot wait for the fault handler's own steps
// (Window64::FaultStrict). False when the pool has no block to give, or outside the guest's slots.
bool GuestSlotOwn(std::uintptr_t backing) noexcept {
#ifdef PS5_NATIVE
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || range->state == nullptr) return false;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (backing < begin || backing >= range->end) return false;
    return PinSlot(*range, (backing - begin) / SparseSlot, false, (backing - begin) % SparseSlot, 1) >= 0; // (within: EDEN_CRAM_PIN_CHECK, EDEN_CRAM_PIN_UNITS)
#else
    (void)backing;
    return false;
#endif
}

// One run of a view: `bytes` of the guest's backing at `backing`, at `view_offset` of the view.
struct GuestViewRun {
    std::size_t view_offset;
    std::uintptr_t backing;
    std::size_t bytes;
};
// `count` runs of the guest's backing, each `bytes` long at `backing`, shown read-write at
// `view_offset` of a new range of `length` bytes; the rest of the range is zeroed memory of its
// own. Everything is in whole 16 KiB pages (the console maps nothing smaller), runs in view order.
// Null (with the reason on stderr) when it cannot be made. Given back with GuestViewUnmap.
std::uint8_t* GuestViewMap(std::size_t length, const GuestViewRun* runs, std::size_t count) noexcept {
#ifdef PS5_NATIVE
    const auto fail = [&](const char* why, std::uint64_t a = 0, std::uint64_t b = 0) -> std::uint8_t* {
        views_failed.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "EDEN_GUEST_VIEW refused length=%#zx runs=%zu: %s (%#llx, %#llx)\n", length, count, why,
                     static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
        return nullptr;
    };
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || range->state == nullptr) return fail("the guest's memory is not in slots");
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (length == 0 || length % FinePage) return fail("length off 16 KiB", length);
    // A run may begin or end inside one of the console's 16 KiB pages (a pool whose first or last
    // such page the guest mapped in part): it is widened to whole pages, which show what lies in
    // line with it in the backing (the chunk's other pages, reserved for the addresses beside).
    // Two runs in one such page are memory scattered in the backing: nothing can show that.
    std::vector<GuestViewRun> widened;
    widened.reserve(count);
    std::size_t cursor = 0;
    for (std::size_t i = 0; i < count; ++i) {
        GuestViewRun run = runs[i];
        if (run.bytes == 0 || run.view_offset % 4096 || run.backing % 4096 || run.bytes % 4096)
            return fail("a run off 4 KiB", run.view_offset, run.backing);
        if ((run.backing - run.view_offset) % FinePage)
            return fail("a run's backing out of step with its guest address (16 KiB)", run.view_offset, run.backing);
        // EDEN_VIEW_WIDEN=0 (diagnosis): such runs are refused, as before.
        static const bool widen = [] {
            const char* value = std::getenv("EDEN_VIEW_WIDEN");
            return value == nullptr || value[0] != '0';
        }();
        if (!widen && (run.view_offset % FinePage || run.bytes % FinePage)) return fail("a run off 16 KiB (EDEN_VIEW_WIDEN=0)", run.view_offset, run.backing);
        const std::size_t lead = run.view_offset % FinePage;
        run.view_offset -= lead, run.backing -= lead, run.bytes += lead;
        run.bytes = (run.bytes + FinePage - 1) / FinePage * FinePage;
        if (run.view_offset < cursor)
            return fail("two runs in one 16 KiB page (the pool's pages are scattered in the backing)", run.view_offset, run.backing);
        if (run.view_offset + run.bytes > length) return fail("a run past the view's end", run.view_offset, run.bytes);
        if (run.backing < begin || run.backing + run.bytes > range->end) return fail("a run outside the guest's memory", run.backing);
        cursor = run.view_offset + run.bytes;
        widened.push_back(run);
    }
    runs = widened.data();
    count = widened.size();
    GuestView made;
    made.length = length;
    if (length <= ViewArenaMax && (made.view = ViewArenaTake(length)) != 0) {
        made.packed = true;
    } else {
        made.span = length + SparseSlot;
        void* address = reinterpret_cast<void*>(cpu_mapping_hint);
        if (sceKernelReserveVirtualRange(&address, made.span, 0, SparseSlot) != 0) return fail("no address space", made.span);
        made.reserved = reinterpret_cast<std::uintptr_t>(address);
        if (!cpu_mapping_range(address, made.span)) {
            DropView(range, made);
            return fail("address space outside the CPU's range", made.reserved);
        }
        // In step with the backing inside a slot, so whole slots are mapped as the large pages they are.
        made.view = made.reserved + (count != 0 ? (runs[0].backing - runs[0].view_offset) % SparseSlot : 0);
    }
    const auto map = [&](std::uintptr_t at, std::size_t bytes, std::int64_t physical, std::size_t alignment) {
        void* where = reinterpret_cast<void*>(at);
        return sceKernelMapDirectMemory(&where, bytes, PROT_READ | PROT_WRITE, MAP_FIXED, physical, alignment) == 0 &&
               where == reinterpret_cast<void*>(at);
    };
    const auto fill = [&](std::size_t from, std::size_t to) {
        for (std::size_t at = from; at < to;) {
            const std::size_t bytes = std::min<std::size_t>(to - at, SparseSlot);
            std::int64_t physical = -1;
            if (eden_direct_low(bytes, FinePage, 12, &physical) != 0) return false;
            made.fills.emplace_back(physical, bytes);
            if (!map(made.view + at, bytes, physical, FinePage)) return false;
            std::memset(reinterpret_cast<void*>(made.view + at), 0, bytes);
            view_fill_bytes.fetch_add(bytes, std::memory_order_relaxed);
            at += bytes;
        }
        return true;
    };
    cursor = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& run = runs[i];
        if (!fill(cursor, run.view_offset)) {
            DropView(range, made);
            return fail("no memory for the unmapped part", cursor, run.view_offset);
        }
        for (std::size_t done = 0; done < run.bytes;) {
            const std::uintptr_t backing = run.backing + done;
            const std::size_t slot = (backing - begin) / SparseSlot;
            const std::size_t within = (backing - begin) % SparseSlot;
            const std::size_t bytes = std::min<std::size_t>(run.bytes - done, SparseSlot - within);
            const std::int64_t physical = PinSlot(*range, slot, true, within, bytes);
            if (physical < 0) {
                DropView(range, made);
                return fail("a slot could not be given a block of its own", backing);
            }
            made.slots.push_back({slot, within, bytes});
            const std::uintptr_t at = made.view + run.view_offset + done;
            const bool whole = within == 0 && bytes == SparseSlot && at % SparseSlot == 0;
            if (!MapPinned(at, slot, within, bytes, physical, whole ? SparseSlot : FinePage)) {
                DropView(range, made);
                return fail("the block could not be mapped once more", backing, at);
            }
            done += bytes;
        }
        if (MemRoomOn()) made.shows.emplace_back(run.backing, run.bytes);
        cursor = run.view_offset + run.bytes;
    }
    if (!fill(cursor, length)) {
        DropView(range, made);
        return fail("no memory for the unmapped part", cursor, length);
    }
    const std::uintptr_t view = made.view;
    views_made.fetch_add(1, std::memory_order_relaxed);
    view_bytes.fetch_add(length, std::memory_order_relaxed);
    {
        std::lock_guard lock{guest_views_mutex};
        guest_views.push_back(std::move(made));
    }
    return reinterpret_cast<std::uint8_t*>(view);
#else
    (void)length, (void)runs, (void)count;
    return nullptr; // the host's guest memory is private: it cannot be mapped twice
#endif
}

void GuestViewUnmap(std::uint8_t* view, std::size_t length) noexcept {
#ifdef PS5_NATIVE
    GuestView gone;
    {
        std::lock_guard lock{guest_views_mutex};
        const auto it = std::find_if(guest_views.begin(), guest_views.end(), [&](const GuestView& each) {
            return each.view == reinterpret_cast<std::uintptr_t>(view);
        });
        if (it == guest_views.end()) {
            std::fprintf(stderr, "EDEN_GUEST_VIEW unmap of an unknown view %p (%#zx)\n", static_cast<void*>(view), length);
            return;
        }
        gone = std::move(*it);
        guest_views.erase(it);
    }
    DropView(guest_range.load(std::memory_order_acquire), gone);
    views_gone.fetch_add(1, std::memory_order_relaxed);
    view_bytes.fetch_sub(gone.length, std::memory_order_relaxed);
#else
    (void)view, (void)length;
#endif
}

// ---- Alias regions (HostMemory::ReserveAliasRegion: the NVN direct renderer's virtual pools) ----
//
// A virtual memory pool is address space of its own into which the game maps pages of its other
// pools (sparse textures' tiles). Its range is reserved here, and each mapping shows the guest's
// backing there for the CPU, slot by slot, pinned as a view's are; the GPU reaches the same pages
// through the physical pool's import.
namespace {
#ifdef PS5_NATIVE
struct AliasPiece {
    std::size_t bytes;
    std::size_t slot;
    std::size_t within; // the slot's byte it begins at
};
std::mutex alias_mutex;
std::map<std::uintptr_t, std::size_t> alias_regions;   // base -> bytes
std::map<std::uintptr_t, AliasPiece> alias_pieces;     // address -> what is mapped there (one slot's worth at most)
std::atomic<std::uint64_t> alias_region_bytes{0}, alias_mapped_bytes{0}, alias_refused{0};
// [at, at + bytes) of an alias region shows nothing again. alias_mutex held.
void AliasUnmapLocked(SparseRange* range, std::uintptr_t at, std::size_t bytes) noexcept {
    const std::uintptr_t end = at + bytes;
    auto it = alias_pieces.upper_bound(at);
    if (it != alias_pieces.begin()) --it;
    while (it != alias_pieces.end() && it->first < end) {
        const std::uintptr_t piece_at = it->first, piece_end = it->first + it->second.bytes;
        const std::size_t slot = it->second.slot, within = it->second.within;
        if (piece_end <= at) {
            ++it;
            continue;
        }
        const std::uintptr_t lo = std::max(piece_at, at), hi = std::min(piece_end, end);
        // (EDEN_VM_HOLE_MERGE) Where the piece goes whole on a side, the reservation also takes the region's
        // free address space on that side, up to the next piece (or the region's end): nothing is mapped in an
        // alias region but its pieces (alias_mutex held).
        std::uintptr_t void_lo = lo, void_hi = hi;
        if (HoleMerge()) {
            auto region = alias_regions.upper_bound(lo);
            if (region != alias_regions.begin() && (--region, lo >= region->first && hi <= region->first + region->second)) {
                const std::uintptr_t region_lo = region->first, region_hi = region->first + region->second;
                if (lo == piece_at) {
                    std::uintptr_t gap = region_lo;
                    if (it != alias_pieces.begin()) {
                        const auto before = std::prev(it);
                        gap = std::max(gap, before->first + before->second.bytes);
                    }
                    if (gap <= lo && lo - gap <= HoleMergeMax) void_lo = gap;
                }
                if (hi == piece_end) {
                    std::uintptr_t gap = region_hi;
                    if (const auto after = std::next(it); after != alias_pieces.end()) gap = std::min(gap, after->first);
                    if (gap >= hi && gap - hi <= HoleMergeMax) void_hi = gap;
                }
            }
        }
        if (ReserveOver(reinterpret_cast<void*>(void_lo), void_hi - void_lo, FinePage) != 1) std::abort();
        if (void_hi - void_lo != hi - lo) hole_merges.fetch_add(1, std::memory_order_relaxed);
        alias_mapped_bytes.fetch_sub(hi - lo, std::memory_order_relaxed);
        it = alias_pieces.erase(it);
        // What is left of the piece on either side stays, each part with a pin of its own.
        bool kept = false;
        if (piece_at < lo) alias_pieces[piece_at] = AliasPiece{lo - piece_at, slot, within}, kept = true;
        if (hi < piece_end) {
            if (kept && range != nullptr) (void)PinSlot(*range, slot, true, within + (hi - piece_at), piece_end - hi); // (Own already: only counted)
            it = alias_pieces.insert_or_assign(hi, AliasPiece{piece_end - hi, slot, within + (hi - piece_at)}).first;
            ++it;
            kept = true;
        }
        if (!kept && range != nullptr) UnpinSlot(*range, slot, within, piece_end - piece_at);
        if (kept && range != nullptr && pin_table.load(std::memory_order_acquire) != nullptr) {
            // (EDEN_CRAM_PIN_CHECK) The pin that stays is the first part's: it was the whole piece's.
            LockSlotRaw(*range, slot);
            if (piece_at < lo) PinShown(slot, within, lo - piece_at, 1);
            else PinShown(slot, within + (hi - piece_at), piece_end - hi, 1);
            PinShown(slot, within, piece_end - piece_at, -1);
            UnlockSlot(*range, slot, SlotState(*range, slot));
        }
    }
}
#endif
} // namespace

namespace {
[[maybe_unused]] void RoomNoteViews(RoomTable& table) { // (EDEN_MEM_ROOM: what the GPU can reach)
#ifdef PS5_NATIVE
    {
        const std::lock_guard lock{guest_views_mutex};
        for (const GuestView& view : guest_views)
            for (const auto& [backing, bytes] : view.shows) RoomNoteImage(&table, reinterpret_cast<const void*>(backing), bytes, RoomShown);
    }
    const std::lock_guard lock{alias_mutex};
    for (const auto& [at, piece] : alias_pieces)
        RoomNoteImage(&table, reinterpret_cast<const void*>(table.begin + piece.slot * SparseSlot + piece.within), piece.bytes, RoomShown);
#else
    (void)table;
#endif
}
} // namespace

// Address space for an alias region of `length` bytes, showing nothing. Null when there is none.
std::uint8_t* GuestAliasReserve(std::size_t length) noexcept {
#ifdef PS5_NATIVE
    const std::size_t bytes = (length + SparseSlot - 1) / SparseSlot * SparseSlot;
    // In the CPU's range, as the views are (the console refused a range at 2^44).
    void* address = reinterpret_cast<void*>(cpu_mapping_hint);
    if (bytes == 0 || sceKernelReserveVirtualRange(&address, bytes, 0, SparseSlot) != 0 ||
        (!cpu_mapping_range(address, bytes) && (munmap(address, bytes), true))) {
        std::fprintf(stderr, "EDEN_GUEST_ALIAS no address space for %#zx bytes\n", bytes);
        return nullptr;
    }
    std::lock_guard lock{alias_mutex};
    alias_regions[reinterpret_cast<std::uintptr_t>(address)] = bytes;
    alias_region_bytes.fetch_add(bytes, std::memory_order_relaxed);
    return static_cast<std::uint8_t*>(address);
#else
    (void)length;
    return nullptr;
#endif
}

// `bytes` of the guest's backing at `backing`, read-write at `at` inside an alias region, in place
// of what was there. Whole 16 KiB pages. False (nothing is mapped there then) when it cannot be.
bool GuestAliasMap(std::uint8_t* at_pointer, std::uintptr_t backing, std::size_t bytes) noexcept {
#ifdef PS5_NATIVE
    const auto at = reinterpret_cast<std::uintptr_t>(at_pointer);
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    const auto refuse = [&](const char* why) {
        if (alias_refused.fetch_add(1, std::memory_order_relaxed) < 16)
            std::fprintf(stderr, "EDEN_GUEST_ALIAS refused at=%#zx backing=%#zx bytes=%#zx: %s\n", at, backing, bytes, why);
        return false;
    };
    if (range == nullptr || range->state == nullptr) return refuse("the guest's memory is not in slots");
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (bytes == 0 || at % FinePage || backing % FinePage || bytes % FinePage) return refuse("off 16 KiB");
    if (backing < begin || backing + bytes > range->end) return refuse("outside the guest's memory");
    std::lock_guard lock{alias_mutex};
    auto region = alias_regions.upper_bound(at);
    if (region == alias_regions.begin() || (--region, at + bytes > region->first + region->second)) return refuse("outside an alias region");
    AliasUnmapLocked(range, at, bytes);
    for (std::size_t done = 0; done < bytes;) {
        const std::uintptr_t from = backing + done;
        const std::size_t slot = (from - begin) / SparseSlot, within = (from - begin) % SparseSlot;
        const std::size_t piece = std::min<std::size_t>(bytes - done, SparseSlot - within);
        const std::int64_t physical = PinSlot(*range, slot, true, within, piece);
        if (physical < 0 || !MapPinned(at + done, slot, within, piece, physical, FinePage)) {
            if (physical >= 0) UnpinSlot(*range, slot, within, piece);
            AliasUnmapLocked(range, at, done);
            return refuse(physical < 0 ? "a slot could not be given a block of its own" : "the block could not be mapped there");
        }
        alias_pieces[at + done] = AliasPiece{piece, slot, within};
        alias_mapped_bytes.fetch_add(piece, std::memory_order_relaxed);
        done += piece;
    }
    return true;
#else
    (void)at_pointer, (void)backing, (void)bytes;
    return false;
#endif
}

void GuestAliasUnmap(std::uint8_t* at, std::size_t bytes) noexcept {
#ifdef PS5_NATIVE
    if (bytes == 0) return;
    const auto address = reinterpret_cast<std::uintptr_t>(at);
    const std::uintptr_t lo = address / FinePage * FinePage, hi = (address + bytes + FinePage - 1) / FinePage * FinePage;
    std::lock_guard lock{alias_mutex};
    AliasUnmapLocked(guest_range.load(std::memory_order_acquire), lo, hi - lo);
#else
    (void)at, (void)bytes;
#endif
}

void GuestAliasRelease(std::uint8_t* region) noexcept {
#ifdef PS5_NATIVE
    std::lock_guard lock{alias_mutex};
    const auto it = alias_regions.find(reinterpret_cast<std::uintptr_t>(region));
    if (it == alias_regions.end()) return;
    AliasUnmapLocked(guest_range.load(std::memory_order_acquire), it->first, it->second);
    if (munmap(region, it->second) != 0) std::abort();
    alias_region_bytes.fetch_sub(it->second, std::memory_order_relaxed);
    alias_regions.erase(it);
#else
    (void)region;
#endif
}

// Views made, given back and refused; bytes shown now, bytes of them the views' own zero memory;
// whole pinned slots a guest free zeroed in place.
void GuestViewCounts(std::uint64_t* made, std::uint64_t* gone, std::uint64_t* failed, std::uint64_t* bytes, std::uint64_t* fill_bytes,
                     std::uint64_t* frees) noexcept {
#ifdef PS5_NATIVE
    *made = views_made.load(std::memory_order_relaxed);
    *gone = views_gone.load(std::memory_order_relaxed);
    *failed = views_failed.load(std::memory_order_relaxed);
    *bytes = view_bytes.load(std::memory_order_relaxed);
    *fill_bytes = view_fill_bytes.load(std::memory_order_relaxed);
#else
    *made = *gone = *failed = *bytes = *fill_bytes = 0;
#endif
    *frees = pinned_frees.load(std::memory_order_relaxed);
}

// (EglantinePS5, measurement) For the walk of the process's memory map (headless/performance.cpp, EDEN_LIMITS):
// out[0..1] the guest's slots [begin, end), out[2..3] the view arena, out[4] the reservations EDEN_VM_HOLE_MERGE
// widened so far. Zero where there is none.
extern "C" void eden_vm_areas(unsigned long long out[5]) noexcept {
    for (int i = 0; i < 5; ++i) out[i] = 0;
#ifdef PS5_NATIVE
    if (SparseRange* const range = guest_range.load(std::memory_order_acquire); range != nullptr) {
        out[0] = range->begin.load(std::memory_order_relaxed);
        out[1] = range->end;
    }
    {
        std::lock_guard lock{view_arena_mutex};
        if (view_arena != 0) out[2] = view_arena, out[3] = view_arena + ViewArenaBytes;
    }
    out[4] = hole_merges.load(std::memory_order_relaxed);
#endif
}
