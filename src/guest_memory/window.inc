// SPDX-License-Identifier: GPL-3.0-or-later
// window.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The 64-bit fastmem window's side of the service: a slot or its pages shown at a window address (AliasGuestSlot, AliasGuestPages) and taken away again.
// Owns: the counts; the entries are the slots' own (slots.inc). Lock: takes the slot's lock, with a limit where the caller is a JIT fault.
// Called by: host_memory.cpp (Window64), inside a fault: no malloc, no mutex.

// ---- The 64-bit fastmem window (src/host_memory.cpp, Window64; backported from ProsperoEden) ----

// (EglantinePS5, EDEN_SWAP_IN) The window's lock of a slot at a JIT fault: a wait for another thread's work on the slot is counted
// as a fault's wait is (HandleGuestWriteFault).
[[maybe_unused]] static void LockSlotForWindow(SparseRange& range, std::size_t slot) noexcept {
    std::uint64_t wait_ns = 0;
    std::uint8_t holder = 0;
    if (LockSlotTimed(range, slot, &wait_ns, &holder, false)) NoteSwapInFault(0, 0, true, wait_ns, holder);
#ifdef PS5_NATIVE
    // (EglantinePS5, EDEN_CRAM_BORROW_MIB) A slot the renderer borrows a block for is Packed but readable: the read that wakes a Packed
    // slot for the window (Window64's Promote) would change nothing. It is made Own here, with that block.
    if (std::uint8_t to = SlotPacked; SlotState(range, slot) == SlotPacked && IsBorrowed(slot) && UnpackUnits(range, slot, &to))
        range.state[slot].store(static_cast<std::uint8_t>(to | SlotLock), std::memory_order_release);
#endif
}

// From a JIT fault in the window: shows the slot at `backing` (2 MiB aligned) at `window_at`. An Own
// slot shows its block, read-write when `writable`; a Zero or Shared slot shows its block read-only
// for a read. A write to a slot without a block of its own sets `promote` and shows nothing: the
// caller promotes it as a write to the backing would and asks again. False otherwise (the access
// then takes the page-table path).
// (EglantinePS5) `within`: the slot's byte the access is at, SIZE_MAX if none is (a slot with marked units shows the others; an access to a
// marked one sets `promote`).
bool AliasGuestSlot(std::uintptr_t backing, std::uintptr_t window_at, bool writable, bool write, bool* promote,
                    [[maybe_unused]] std::size_t within) noexcept {
#ifdef PS5_NATIVE
    auto* range = guest_range.load(std::memory_order_acquire);
    if (!range || !range->state || !range->aliases) return false;
    if (!window_seen.load(std::memory_order_relaxed)) window_seen.store(true, std::memory_order_relaxed);
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (backing < begin || backing >= range->end || (backing - begin) % SparseSlot || window_at % SparseSlot) return false;
    const std::size_t slot = (backing - begin) / SparseSlot;
    LockSlotForWindow(*range, slot); // (EglantinePS5: its wait counted, EDEN_SWAP_IN)
    const std::uint8_t state = SlotState(*range, slot);
    std::int64_t physical = -1;
    const std::uint32_t marked = state == SlotHoled ? PinMarked(slot) : 0;
    const bool in_units = PinnedUnits(slot, state); // (EDEN_CRAM_PIN_UNITS)
    if (within < SparseSlot && (marked & PinUnitMask(within, 1)) != 0) {
        *promote = true;
    } else if (in_units) {
        bool zero = false;
        if (within < SparseSlot && (PinnedUnitAt(slot, within / SwapUnit, &zero) < 0 || (zero && write))) *promote = true;
        else physical = 0; // (each unit's own: PinMapUnits)
    } else if (state == SlotOwn || state == SlotHoled) {
        physical = range->physical[slot];
    } else if (write || state == SlotPacked || state == SlotIdle) {
        *promote = true; // (a Packed or Idle slot is woken by any access, as through the backing)
    } else if (state == SlotZero) {
        physical = zero_block, writable = false;
    } else if (state == SlotShared || state == SlotClean) {
        physical = range->physical[slot], writable = false;
    }
    bool shown = false;
    if (physical >= 0) {
        const int protection = writable ? PROT_READ | PROT_WRITE : PROT_READ;
        const std::uintptr_t entry = window_at | (writable ? 0 : AliasReadOnly);
        bool known = false;
        const auto show = [&]() noexcept {
            Eden::Fastmem::WindowCall call{Eden::Fastmem::CallShowSlot};
            return in_units ? PinMapUnits(window_at, slot, writable) : marked != 0 ? PinMapAround(window_at, protection, physical, marked) : MapSlot(window_at, protection, physical);
        };
        std::uintptr_t* const alias = SlotAliasEntry(*range, slot, window_at, &known);
        if (known && *alias == entry && in_units && within < SparseSlot) {
            // (EDEN_CRAM_PIN_PARTS) The region shows the slot, but maybe not this unit: DropSlotUnits voids units and leaves the entry, and a unit that
            // then kept its memory, or that reads as zeroes, was shown by nobody. Taken as shown, the access faulted again without end
            // (run 415c: frozen at 286 s, four guest cores in the fault handler in every look at them).
            Eden::Fastmem::WindowCall call{Eden::Fastmem::CallShowPieces};
            shown = PinMapUnit(window_at, slot, within / SwapUnit, writable);
            if (!shown) { // (what is mapped there is not known now)
                VoidWindowRegion(window_at);
                *alias = 0;
                aliases_dropped.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (known) {
            // Another core showed it first, or it shows it read-only or in pieces.
            shown = *alias == entry || (show() && ((*alias = entry), true));
        } else if (alias && show()) {
            *alias = entry;
            shown = true;
            aliases_made.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!shown) aliases_refused.fetch_add(1, std::memory_order_relaxed);
    UnlockSlot(*range, slot, state);
    return shown;
#else
    (void)backing, (void)window_at, (void)writable, (void)write, (void)promote;
    return false; // the host's guest memory is private: nothing to alias
#endif
}

// From a JIT fault in a window region that cannot show a whole block (not on a 2 MiB boundary of the
// backing, or partly protected): shows the 16 KiB at `backing` of an Own slot at `at`, inside the
// window region `region_at`. The slot's entry names the whole region, so any change of the slot voids
// it. A write to a slot that is not Own sets `promote`, as for AliasGuestSlot.
bool AliasGuestPages(std::uintptr_t backing, std::uintptr_t at, std::uintptr_t region_at, std::size_t pieces, bool writable,
                     bool write, bool* promote) noexcept;
bool AliasGuestPage(std::uintptr_t backing, std::uintptr_t at, std::uintptr_t region_at, bool writable, bool write,
                    bool* promote) noexcept {
    return AliasGuestPages(backing, at, region_at, 1, writable, write, promote);
}

// (EglantinePS5) EDEN_FASTMEM64_FINE_PIECES (default 1 since pgo-use201; =0: refused, as before): reads of Fine slots through the
// window are shown the slot's 16 KiB pieces (AliasGuestPages below). The counters: faults served so, pieces shown.
std::atomic<std::uint64_t> fine_pieces_shown{0}, fine_piece_faults{0};
bool FinePieces() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_FASTMEM64_FINE_PIECES");
        return value == nullptr || value[0] != '0';   // default on since pgo-use201 (cold 2P 96.5 vs 93.2, table reads ~15x fewer); =0 off
    }();
    return on;
}
void GuestFinePiecesReport(char* out, std::size_t size) noexcept {
    std::snprintf(out, size, "fine_pieces=%d/%llu/%llu unfine=%.1fms/%llu/%llu/%llu/%llu", FinePieces() ? 1 : 0,
                  static_cast<unsigned long long>(fine_piece_faults.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(fine_pieces_shown.load(std::memory_order_relaxed)),
                  static_cast<double>(unfine_ns.load(std::memory_order_relaxed)) / 1e6,
                  static_cast<unsigned long long>(unfine_times[0].load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(unfine_times[1].load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(unfine_times[2].load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(unfine_times[3].load(std::memory_order_relaxed)));
}
// (EglantinePS5, measurement) Whether the slot at `backing` is Fine now (no lock: for the window's counters).
bool GuestSlotIsFine(std::uintptr_t backing) noexcept {
    auto* range = guest_range.load(std::memory_order_acquire);
    if (!range || !range->state) return false;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (backing < begin || backing >= range->end) return false;
    return SlotState(*range, (backing - begin) / SparseSlot) == SlotFine;
}

// (EglantinePS5) As AliasGuestPage for `pieces` 16 KiB pieces in a row, all in the slot at `backing`, in one mapping
// (host_memory.cpp, Window64::ShowPiece with EDEN_FASTMEM64_PIECE_RUN).
bool AliasGuestPages(std::uintptr_t backing, std::uintptr_t at, std::uintptr_t region_at, std::size_t pieces, bool writable,
                     bool write, bool* promote) noexcept {
#ifdef PS5_NATIVE
    auto* range = guest_range.load(std::memory_order_acquire);
    if (!range || !range->state || !range->aliases || pieces == 0) return false;
    if (!window_seen.load(std::memory_order_relaxed)) window_seen.store(true, std::memory_order_relaxed);
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (backing < begin || backing >= range->end || (backing - begin) % FinePage || at % FinePage) return false;
    const std::size_t slot = (backing - begin) / SparseSlot;
    const std::size_t bytes = pieces * FinePage;
    if ((backing - begin) % SparseSlot + bytes > SparseSlot) return false;
    LockSlotForWindow(*range, slot); // (EglantinePS5: its wait counted, EDEN_SWAP_IN)
    const std::uint8_t state = SlotState(*range, slot);
    bool shown = false;
    // A Zero slot shows the zero block and a Shared one its shared block, read-only; a write there
    // promotes the slot first (the caller). A Fine slot keeps its pages apart: not shown.
    const std::size_t offset = backing - SlotAddress(*range, slot);
    std::int64_t physical = -1;
    const bool in_units = PinnedUnits(slot, state); // (EDEN_CRAM_PIN_UNITS)
    if (state == SlotHoled && (PinMarked(slot) & PinUnitMask(offset, bytes)) != 0) {
        *promote = true; // (EDEN_CRAM_PIN_CHECK: the unit is asked for, as a Packed one)
    } else if (in_units) {
        // Pieces of one unit, or of units in a row in memory; others are asked for piece by piece.
        const std::size_t first = offset / SwapUnit, last = (offset + bytes - 1) / SwapUnit;
        bool zero = false, also = false, row = true;
        const std::int64_t from = PinnedUnitAt(slot, first, &zero);
        for (std::size_t u = first + 1; u <= last && row; ++u)
            row = from >= 0 && PinnedUnitAt(slot, u, &also) == from + static_cast<std::int64_t>((u - first) * SwapUnit) && also == zero;
        if (from < 0 || (zero && write)) *promote = true;
        else if (row) physical = from + static_cast<std::int64_t>(offset % SwapUnit);
        if (zero) writable = false, unit_slots[slot].window_zero |= PinUnitMask(offset, bytes);
    } else if (state == SlotOwn || state == SlotHoled || (!write && (state == SlotShared || state == SlotClean))) {
        physical = range->physical[slot] >= 0 ? range->physical[slot] + std::int64_t(offset) : -1;
    } else if (!write && state == SlotZero) {
        physical = zero_block + std::int64_t(offset);
    } else if (write || state == SlotPacked || state == SlotIdle) {
        *promote = true;
    }
    if (state != SlotOwn && state != SlotHoled && !in_units) writable = false;
    if (state == SlotFine && !write && FinePieces() && range->fine_zero != nullptr && range->physical[slot] >= 0 &&
        zero_block >= 0) {
        // (EglantinePS5) EDEN_FASTMEM64_FINE_PIECES: a read of a Fine slot is shown its pieces as the slot itself
        // shows them, read-only: the pages of zeroes from the zero block, the others from the slot's compact block
        // (MakeFine: in page order), one mapping for each run of the same kind. Refused before, which took the
        // reading site off the window for the rest of the session (and of later ones: the sites are kept), whatever
        // it read afterwards; a slot is Fine for a while only (a write makes it whole: of 1902 slots made Fine in a
        // cold 2P run of a racing game 1768 were whole again by its end, bench-pp1-2p) and ~13,000 of the run's
        // 25,600 sites taken off the window were reads of such slots (refused: slot).
        // As for every alias, the slot's entry names the region, and whatever changes a Fine slot (PromoteFine,
        // ReturnSlot, ReleaseServiceBlocks) drops its aliases first, under the slot's lock (held here).
        bool known = false;
        std::uintptr_t* const entry = SlotAliasEntry(*range, slot, region_at, &known);
        if (entry != nullptr) {
            const std::uint64_t* const zero = &range->fine_zero[slot * 2];
            const auto is_zero = [zero](std::size_t page) noexcept { return ((zero[page >> 6] >> (page & 63)) & 1) != 0; };
            const std::size_t first = offset / FinePage;
            std::size_t rank = 0;  // the kept pages before `first`: where its run starts in the compact block
            for (std::size_t page = 0; page < first; ++page) rank += !is_zero(page);
            std::size_t done = 0;
            bool ok = true;
            for (std::size_t page = first; page < first + pieces && ok;) {
                const bool zeroes = is_zero(page);
                std::size_t end = page + 1;
                while (end < first + pieces && is_zero(end) == zeroes) ++end;
                const std::size_t run = (end - page) * FinePage;
                void* const want = reinterpret_cast<void*>(at + (page - first) * FinePage);
                void* address = want;
                const std::int64_t from = zeroes ? zero_block + std::int64_t(page * FinePage)
                                                 : range->physical[slot] + std::int64_t(rank * FinePage);
                {
                    Eden::Fastmem::WindowCall call{Eden::Fastmem::CallShowPieces};
                    ok = sceKernelMapDirectMemory(&address, run, PROT_READ, MAP_FIXED, from, FinePage) == 0 && address == want;
                }
                if (ok) done += run;
                if (!zeroes) rank += end - page;
                page = end;
            }
            if (ok) {
                if (!known) aliases_made.fetch_add(1, std::memory_order_relaxed);
                *entry = AliasOfPieces(known ? *entry : 0, region_at, at, offset);
                shown = true;
                fine_pieces_shown.fetch_add(pieces, std::memory_order_relaxed);
                fine_piece_faults.fetch_add(1, std::memory_order_relaxed);
            } else if (done != 0) {
                VoidWindowRegion(at, done);  // (the caller takes the pieces as not shown)
            }
        }
    } else
    if (physical >= 0) {
        bool known = false;
        std::uintptr_t* const entry = SlotAliasEntry(*range, slot, region_at, &known);
        void* address = reinterpret_cast<void*>(at);
        const auto show = [&]() noexcept {
            Eden::Fastmem::WindowCall call{Eden::Fastmem::CallShowPieces};
            return sceKernelMapDirectMemory(&address, bytes, writable ? PROT_READ | PROT_WRITE : PROT_READ, MAP_FIXED, physical,
                                            FinePage) == 0;
        };
        if (entry && show() && address == reinterpret_cast<void*>(at)) {
            if (!known) aliases_made.fetch_add(1, std::memory_order_relaxed);
            *entry = AliasOfPieces(known ? *entry : 0, region_at, at, offset);
            shown = true;
        }
    }
    if (!shown) aliases_refused.fetch_add(1, std::memory_order_relaxed);
    UnlockSlot(*range, slot, state);
    return shown;
#else
    (void)backing, (void)at, (void)region_at, (void)pieces, (void)writable, (void)write, (void)promote;
    return false;
#endif
}

// The window region at `window_at` no longer shows the slot at `backing` (guest unmap, protection).
// True when it did.
// (EglantinePS5) `voided`: the region was shown nothing again since the caller's last mapping there
// (true on return when this call did it). Window64 drops a region shown in pieces once for each slot
// its pieces came from, and a racing game's chunks come from a slot each, nearly (aliases made ~=
// pieces shown): the region was reserved again once a slot, each time a system call on the game's
// thread that maps and unmaps its course memory. Window64 holds its lock through a drop and every
// mapping in the window is made under it, so nothing is shown in the region between the first void
// and the last slot's entry going. Null: voided for each entry, as before.
std::atomic<std::uint64_t> alias_voids_spared{0};
bool DropGuestAlias(std::uintptr_t backing, std::uintptr_t window_at, bool* voided) noexcept {
    auto* range = guest_range.load(std::memory_order_acquire);
    if (!range || !range->state || !range->aliases) return false;
    if (!window_seen.load(std::memory_order_relaxed)) window_seen.store(true, std::memory_order_relaxed);
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (backing < begin || backing >= range->end) return false;
    const std::size_t slot = (backing - begin) / SparseSlot;
    bool dropped = false;
    LockSlotRaw(*range, slot);
    for (unsigned i = 0; i < AliasesPerSlot; ++i)
        if (auto& alias = range->aliases[slot * AliasesPerSlot + i]; alias && (alias & ~AliasFlags) == window_at) {
            if (voided == nullptr || !*voided) {
                VoidWindowRegion(window_at);
                if (voided != nullptr) *voided = true;
            } else {
                alias_voids_spared.fetch_add(1, std::memory_order_relaxed);
            }
            alias = 0;
            dropped = true;
            aliases_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    UnlockSlot(*range, slot, SlotState(*range, slot));
    return dropped;
}
bool DropGuestAlias(std::uintptr_t backing, std::uintptr_t window_at) noexcept {
    return DropGuestAlias(backing, window_at, nullptr);
}
// (EglantinePS5) Whether the slot at `backing` has an entry for the window region at `window_at`: something of
// it shown there, and the region voided whole when the slot changes (DropSlotAliases). An entry goes only with
// such a void (or a drop under Window64's lock), so an entry there before a promotion and gone after it means
// the region was voided meanwhile (Window64::ShowPiece).
bool GuestAliasShown(std::uintptr_t backing, std::uintptr_t window_at) noexcept {
    auto* range = guest_range.load(std::memory_order_acquire);
    if (!range || !range->state || !range->aliases) return false;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (backing < begin || backing >= range->end) return false;
    const std::size_t slot = (backing - begin) / SparseSlot;
    bool shown = false;
    LockSlotRaw(*range, slot);
    for (unsigned i = 0; i < AliasesPerSlot && !shown; ++i)
        if (const auto alias = range->aliases[slot * AliasesPerSlot + i]; alias && (alias & ~AliasFlags) == window_at) shown = true;
    UnlockSlot(*range, slot, SlotState(*range, slot));
    return shown;
}
// (EglantinePS5, EDEN_FASTMEM64_RESHOW) How many of the *before and *after 16 KiB pieces beside the one at `backing` one mapping can show with
// it: all of them in most slots, in a pinned slot in units (EDEN_CRAM_PIN_UNITS) those whose units lie in line in memory. A hint: AliasGuestPages looks again.
void GuestPieceRun(std::uintptr_t backing, std::size_t* before, std::size_t* after) noexcept {
#ifdef PS5_NATIVE
    auto* range = guest_range.load(std::memory_order_acquire);
    if (!range || !range->state) return;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (backing < begin || backing >= range->end) return;
    const std::size_t slot = (backing - begin) / SparseSlot;
    LockSlotRaw(*range, slot);
    const std::uint8_t state = SlotState(*range, slot);
    if (PinnedUnits(slot, state)) {
        constexpr std::size_t Per = SwapUnit / FinePage;
        const std::size_t offset = backing - SlotAddress(*range, slot), unit = offset / SwapUnit, in = offset % SwapUnit / FinePage;
        bool zero = false, also = false;
        const std::int64_t from = PinnedUnitAt(slot, unit, &zero);
        std::size_t low = 0, high = 0;
        const auto in_line = [&](std::size_t other) noexcept {
            const std::int64_t want = from + (static_cast<std::int64_t>(other) - static_cast<std::int64_t>(unit)) * static_cast<std::int64_t>(SwapUnit);
            return PinnedUnitAt(slot, other, &also) == want && also == zero;
        };
        if (from >= 0) {
            low = in, high = Per - 1 - in;
            for (std::size_t u = unit + 1; u < SwapUnits && high < *after && in_line(u); ++u) high += Per;
            for (std::size_t u = unit; u > 0 && low < *before && in_line(u - 1); --u) low += Per;
        }
        *before = std::min(*before, low);
        *after = std::min(*after, high);
    }
    UnlockSlot(*range, slot, state);
#else
    (void)backing, (void)before, (void)after;
#endif
}
// (EglantinePS5) [at, at + bytes) of a window region, 16 KiB pieces Window64 showed there, shows nothing
// again (Window64 holds its lock: see Window64::DropPieces). The slots' entries stay: a change of
// their slots still voids the whole region.
void VoidGuestWindowPieces(std::uintptr_t at, std::size_t bytes) noexcept {
    if (bytes == 0 || at % FinePage || bytes % FinePage || bytes > SparseSlot) std::abort();
    VoidWindowRegion(at, bytes);
}
// (EglantinePS5, measurement) The window's mapping calls (fastmem.h, window_calls) as text for the
// EDEN_FASTMEM64 line: kind=all/guest/guest_ms.
void GuestWindowCallReport(char* out, std::size_t size) noexcept {
    if (size) out[0] = 0;
    static const char* const names[Eden::Fastmem::CallKinds] = {"void", "void_unmap", "piece_void", "piece_show", "slot_show"};
    auto& calls = Eden::Fastmem::window_calls;
    std::size_t used = 0;
    for (unsigned kind = 0; kind < Eden::Fastmem::CallKinds && used < size; ++kind)
        used += std::snprintf(out + used, size - used, "%s%s=%llu/%llu/%.1f", kind ? " " : "", names[kind],
                              static_cast<unsigned long long>(calls.all[kind].load(std::memory_order_relaxed)),
                              static_cast<unsigned long long>(calls.guest[kind].load(std::memory_order_relaxed)),
                              calls.guest_ns[kind].load(std::memory_order_relaxed) / 1e6);
    if (used < size)
        std::snprintf(out + used, size - used, " voids_spared=%llu aliases_evicted=%llu",
                      static_cast<unsigned long long>(alias_voids_spared.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(aliases_evicted.load(std::memory_order_relaxed)));
}

void GuestAliasCounts(std::uint64_t* made, std::uint64_t* dropped, std::uint64_t* refused) noexcept {
    *made = aliases_made.load(std::memory_order_relaxed);
    *dropped = aliases_dropped.load(std::memory_order_relaxed);
    *refused = aliases_refused.load(std::memory_order_relaxed);
}

