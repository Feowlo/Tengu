// SPDX-License-Identifier: GPL-3.0-or-later
// kernel.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// What the guest's kernel tells the service: memory handed out, cleared, filled, freed, discarded. A slot freed or cleared whole goes back to zeroes.
// Owns: no data but its counts. Lock: takes each slot's lock.
// Called by: k_page_heap.cpp, k_memory_manager.cpp, k_page_table_base.cpp, host_memory.cpp, the GPU's writes (WriteGuestMemory).

// ---- What the guest's kernel tells the service ----



// The guest's kernel hands pages out: they are committed now only without the service.
void CommitGuestMemoryOnHandOut(std::uint64_t offset, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range != nullptr && range->promote) return;
    CommitGuestMemory(offset, bytes);
}

// The guest's kernel fills pages (`at` is the backing at `offset`). With the service, a fill with
// zeroes leaves Zero slots alone and gives whole Own or Shared slots back; anything else is written.
void ClearGuestMemory(std::uint8_t* at, std::uint64_t offset, std::size_t bytes, int fill) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || !range->promote || fill != 0) {
        if (range != nullptr && !range->promote) CommitGuestMemory(offset, bytes);
        std::memset(at, fill, bytes); // (with the service, a write to a Zero slot promotes it)
        return;
    }
    const std::uint64_t end = offset + bytes;
    for (std::uint64_t cursor = offset; cursor < end;) {
        const std::size_t slot = static_cast<std::size_t>(cursor / SparseSlot);
        const std::uint64_t slot_end = (cursor / SparseSlot + 1) * SparseSlot;
        const std::uint64_t piece_end = std::min(end, slot_end);
        const bool whole = cursor % SparseSlot == 0 && piece_end == slot_end;
        if (whole) {
            LockSlot(*range, slot);
            const auto state = SlotState(*range, slot);
            SettleEnd(*range, slot);
            if (SlotPinned(slot)) {
                ZeroPinnedSlot(*range, slot);
                UnlockSlot(*range, slot, state);
                cursor = piece_end;
                continue;
            }
            if (state != SlotZero) {
                ReturnSlot(*range, slot);
                counters.returns_clear.fetch_add(1, std::memory_order_relaxed);
            }
            UnlockSlot(*range, slot, SlotZero);
        } else if (SlotState(*range, slot) != SlotZero) {
            std::memset(at + (cursor - offset), 0, static_cast<std::size_t>(piece_end - cursor));
        }
        cursor = piece_end;
    }
}

// A page the guest's kernel fills one at a time (optimized allocation): the same rule.
void FillGuestMemory(std::uint8_t* at, int fill, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range != nullptr && range->promote && fill == 0) {
        const auto begin = range->begin.load(std::memory_order_relaxed);
        const auto address = reinterpret_cast<std::uintptr_t>(at);
        if (address >= begin && address < range->end && SlotState(*range, (address - begin) / SparseSlot) == SlotZero)
            return;
    }
    std::memset(at, fill, bytes);
}

// The emulated GPU writes into the guest's memory (DMA clears and copies, inline-to-memory
// uploads; video_core's MemoryManager and DeviceMemoryManager). On a second-generation console a GPU clear of
// memory nothing has touched costs nothing; here the copy's first byte gave the slot a 2 MiB
// block of the pool, to hold zeroes the slot already read as. Zeroes over a Zero slot change
// nothing (a Zero slot reads as zeroes at the moment it is looked at, so skipping the write is the
// same as making it then), so they are skipped. Anything else is copied as before.
// EDEN_GPU_ZERO_SKIP=0 copies everything.
namespace {
bool GpuZeroSkip() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_GPU_ZERO_SKIP");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}
bool BytesZero(const std::uint8_t* bytes, std::size_t size) noexcept {
    std::size_t i = 0;
    for (; i < size && (reinterpret_cast<std::uintptr_t>(bytes + i) & 7) != 0; ++i)
        if (bytes[i] != 0) return false;
    for (; i + 8 <= size; i += 8) {
        std::uint64_t word;
        std::memcpy(&word, bytes + i, sizeof(word));
        if (word != 0) return false;
    }
    for (; i < size; ++i)
        if (bytes[i] != 0) return false;
    return true;
}
} // namespace

void WriteGuestMemory(std::uint8_t* at, const void* source, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    const auto address = reinterpret_cast<std::uintptr_t>(at);
    const std::uintptr_t begin = range != nullptr ? range->begin.load(std::memory_order_relaxed) : 0;
    if (range == nullptr || !range->promote || !GpuZeroSkip() || address < begin ||
        address + bytes > range->end) {
        std::memcpy(at, source, bytes);
        return;
    }
    const auto* from = static_cast<const std::uint8_t*>(source);
    for (std::uintptr_t cursor = address; bytes != 0;) {
        const std::uintptr_t into = cursor - begin;
        const std::size_t slot = static_cast<std::size_t>(into / SparseSlot);
        const std::size_t piece = std::min<std::size_t>(bytes, SparseSlot - into % SparseSlot);
        if (SlotState(*range, slot) != SlotZero || !BytesZero(from, piece)) {
            std::memcpy(reinterpret_cast<std::uint8_t*>(cursor), from, piece);
        } else {
            counters.gpu_zero_skipped.fetch_add(piece, std::memory_order_relaxed);
        }
        cursor += piece;
        from += piece;
        bytes -= piece;
    }
}

// The guest's kernel freed pages (a free block of 2 MiB or more in its page heap): every slot they
// cover whole goes back. EDEN_GUEST_FREE_RETURN=0 keeps freed slots held until they are reused.
bool ReturnFreedSlots() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_GUEST_FREE_RETURN");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

void GuestMemoryFreed(std::uint64_t offset, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || !range->promote || bytes < SparseSlot || !ReturnFreedSlots()) return;
    const std::uint64_t first = (offset + SparseSlot - 1) / SparseSlot;
    const std::uint64_t last = (offset + bytes) / SparseSlot; // exclusive
    for (std::uint64_t slot = first; slot < last; ++slot) {
        LockSlot(*range, static_cast<std::size_t>(slot));
        SettleEnd(*range, static_cast<std::size_t>(slot));
        if (SlotPinned(static_cast<std::size_t>(slot))) {
            ZeroPinnedSlot(*range, static_cast<std::size_t>(slot));
            UnlockSlot(*range, static_cast<std::size_t>(slot), SlotState(*range, static_cast<std::size_t>(slot)));
            continue;
        }
        if (SlotState(*range, static_cast<std::size_t>(slot)) != SlotZero) {
            ReturnSlot(*range, static_cast<std::size_t>(slot));
            counters.returns_free.fetch_add(1, std::memory_order_relaxed);
        }
        UnlockSlot(*range, static_cast<std::size_t>(slot), SlotZero);
    }
}

// The guest's kernel freed pages that do not make a free block of 2 MiB (a region's tail, a page
// group's blocks): GuestMemoryFreed never sees them, and the slot they sit in stays held whole.
// A racing game unmaps ~1.7 GB in a 5-minute session in pieces of ~370 KiB, and ~640 MiB of it was never
// given back. Nothing in the guest can read freed pages (the kernel fills or hands them out again
// before use), so they are cleared where the slot has a block of its own; the scanner then gives
// back the slot (all zero) or its pages of zeroes (Fine). EDEN_GUEST_FREE_ZERO=0 leaves them.
bool ZeroFreedParts() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_GUEST_FREE_ZERO");
        return value == nullptr || value[0] != '0';
    }();
    return on;
}

// (EglantinePS5) EDEN_GUEST_FREE_DEFER (default 0 = cleared at once, as before; 1 = deferred to the reserve keeper): the guest's kernel's freed pages
// are not cleared on the freeing thread but marked, a bit per 4 KiB page, and cleared by the reserve keeper's thread
// (every 100 ms) under the slot's lock; a page the kernel hands out again first (KPageHeap::HandOut, a kept chunk page
// taken again: GuestMemoryHandedOut) loses its mark under the same lock, so it is never cleared after it was handed out,
// and is not cleared at all (the kernel fills what it hands out). The game's thread that maps and unmaps course memory
// cleared ~5.7 GiB a cold 2P run itself (bench-mz1-2p, freed_parts_cleared), memset on the serial path of its frames.
// Nothing reads freed pages (above): only how soon the scanner sees them as zeroes changes, by up to ~100 ms.
// Takes the marks off [offset, offset + bytes): from the kernel's allocator as it hands the pages out (any thread,
// under its pool's lock). A slot with marks in the range is locked while they go, so a clear in progress ends first.
void GuestMemoryHandedOut(std::uint64_t offset, std::size_t bytes) noexcept {
    auto* const table = pending_clear.load(std::memory_order_acquire);   // (set once, before any page is marked)
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (table == nullptr || range == nullptr || bytes == 0) return;
    const std::uint64_t first_page = offset / PendingPage, end_page = (offset + bytes + PendingPage - 1) / PendingPage;
    if (end_page > pending_clear_words * 64) return;
    for (std::uint64_t page = first_page; page < end_page;) {
        const std::uint64_t slot = page * PendingPage / SparseSlot;
        const std::uint64_t slot_end = std::min<std::uint64_t>(end_page, (slot + 1) * (SparseSlot / PendingPage));
        bool any = false;
        for (std::uint64_t p = page; p < slot_end && !any;) {
            const std::uint64_t word = p / 64, start = p % 64, count = std::min<std::uint64_t>(64 - start, slot_end - p);
            const std::uint64_t bits = (count == 64 ? ~0ull : ((1ull << count) - 1)) << start;
            any = (table[word].load(std::memory_order_acquire) & bits) != 0;
            p += count;
        }
        if (any) {
            LockSlot(*range, static_cast<std::size_t>(slot));
            const std::uint8_t state = SlotState(*range, static_cast<std::size_t>(slot));
            for (std::uint64_t p = page; p < slot_end;) {
                const std::uint64_t word = p / 64, start = p % 64, count = std::min<std::uint64_t>(64 - start, slot_end - p);
                const std::uint64_t bits = (count == 64 ? ~0ull : ((1ull << count) - 1)) << start;
                const std::uint64_t had = table[word].fetch_and(~bits, std::memory_order_acq_rel) & bits;
                pending_handed_bytes.fetch_add(static_cast<std::uint64_t>(__builtin_popcountll(had)) * PendingPage,
                                               std::memory_order_relaxed);
                p += count;
            }
            UnlockSlot(*range, static_cast<std::size_t>(slot), state);
        }
        page = slot_end;
    }
}
void GuestMemoryFreedPart(std::uint64_t offset, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || !range->promote || bytes == 0 || !ZeroFreedParts()) return;
    const std::size_t slots = (range->end - range->begin.load(std::memory_order_relaxed)) / SparseSlot;
    freed_part_calls.fetch_add(1, std::memory_order_relaxed);
#ifdef PS5_NATIVE
    if (MarkPendingClear(*range, offset, bytes)) return;
#endif
    for (std::uint64_t at = offset, end = offset + bytes; at < end;) {
        const std::size_t slot = static_cast<std::size_t>(at / SparseSlot);
        const std::uint64_t slot_end = std::min<std::uint64_t>(end, (at / SparseSlot + 1) * SparseSlot);
        if (slot >= slots) break;
        LockSlotRaw(*range, slot);
        std::uint8_t state = SlotState(*range, slot);
        if (state == SlotHoled && PinUnmark(*range, slot, PinUnitMask(at % SparseSlot, static_cast<std::size_t>(slot_end - at)), PinService) == 0)
            state = SlotOwn; // (EDEN_CRAM_PIN_CHECK)
        if (state == SlotOwn || state == SlotHoled) {
            std::memset(reinterpret_cast<void*>(SlotAddress(*range, slot) + at % SparseSlot), 0,
                        static_cast<std::size_t>(slot_end - at));
            freed_part_bytes.fetch_add(slot_end - at, std::memory_order_relaxed);
        }
#ifdef PS5_NATIVE
        else if (PinnedUnits(slot, state)) { // (EDEN_CRAM_PIN_UNITS: in the units that have their memory)
            for (std::uint64_t from = at; from < slot_end;) {
                const std::uint64_t to = std::min<std::uint64_t>(slot_end, (from / SwapUnit + 1) * SwapUnit);
                if (unit_slots[slot].here >> (from % SparseSlot / SwapUnit) & 1)
                    std::memset(reinterpret_cast<void*>(SlotAddress(*range, slot) + from % SparseSlot), 0, static_cast<std::size_t>(to - from));
                from = to;
            }
        }
#endif
        UnlockSlot(*range, slot, state);
        at = slot_end;
    }
}

// (EglantinePS5) Pages whose content the GPU holds a copy of and nothing will read again (the NVN
// direct renderer's sparse textures, once uploaded: nvn_sparse_discard): cleared as freed pages are
// (GuestMemoryFreedPart), so the scanner gives back their slots, except in slots a GPU view pins
// (the GPU may read those). Returns the bytes cleared.
std::atomic<std::uint64_t> discarded_bytes{0};
std::atomic<std::uint64_t> discard_refused[9]{};   // by slot state (0-6), 7 pinned, 8 past the range
std::size_t GuestMemoryDiscard(std::uint64_t offset, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || !range->promote || bytes == 0) return 0;
    const std::size_t slots = (range->end - range->begin.load(std::memory_order_relaxed)) / SparseSlot;
    std::size_t cleared = 0;
    for (std::uint64_t at = offset, end = offset + bytes; at < end;) {
        const std::size_t slot = static_cast<std::size_t>(at / SparseSlot);
        const std::uint64_t slot_end = std::min<std::uint64_t>(end, (at / SparseSlot + 1) * SparseSlot);
        if (slot >= slots) { discard_refused[8].fetch_add(1, std::memory_order_relaxed); break; }
        if (SlotState(*range, slot) == SlotHoled) { // (pinned: refused, and its marked units left alone)
            discard_refused[7].fetch_add(1, std::memory_order_relaxed);
            at = slot_end;
            continue;
        }
        LockSlot(*range, slot);
        const std::uint8_t state = SlotState(*range, slot);
        if (state == SlotOwn && !SlotPinned(slot)) {
            std::memset(reinterpret_cast<void*>(SlotAddress(*range, slot) + at % SparseSlot), 0,
                        static_cast<std::size_t>(slot_end - at));
            cleared += slot_end - at;
        } else {
            discard_refused[state == SlotOwn ? 7 : (state & SlotMask) < 7 ? (state & SlotMask) : 8].fetch_add(1, std::memory_order_relaxed);
        }
        UnlockSlot(*range, slot, state);
        at = slot_end;
    }
    discarded_bytes.fetch_add(cleared, std::memory_order_relaxed);
    return cleared;
}
// The same for the page at backing address `pointer` (Core::Memory's GetPointer): its offset from
// the guest memory range's own start (the NVN renderer's backing_base is another view's base).
std::size_t GuestMemoryDiscardAt(const void* pointer, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    const auto at = reinterpret_cast<std::uintptr_t>(pointer);
    if (range == nullptr) return 0;
    const std::uintptr_t begin = range->begin.load(std::memory_order_relaxed);
    if (at < begin || at + bytes > range->end) {
        discard_refused[8].fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    return GuestMemoryDiscard(at - begin, bytes);
}
std::uint64_t GuestMemoryDiscarded() noexcept { return discarded_bytes.load(std::memory_order_relaxed); }

// Memory the game freed with one of its SDK's allocators (Eglantine/src/core/arm/dynarmic/free_hooks.h,
// EDEN_FREE_HOOKS=1): [offset, offset + bytes) is the inside of the freed block, already clear of the
// allocator's records. Whole slots go back as GuestMemoryFreed's do; the pages of other slots are
// cleared where the slot has a block of its own, for the scanner, as GuestMemoryFreedPart's are. A
// slot the GPU's caches still hold pages of is left alone (the GPU runs frames behind the game, and
// may still read what the game has just freed; giving back destroyed GPU memory ended a racing game
// sessions, the author's measurements): EDEN_FREE_HOOKS_GPU=1 gives those back too. Returns the
// bytes given back or cleared.
std::size_t GuestMemoryFreedByGame(std::uint64_t offset, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || !range->promote || bytes == 0) return 0;
    static const bool gpu_too = [] {
        const char* value = std::getenv("EDEN_FREE_HOOKS_GPU");
        return value != nullptr && value[0] == '1';
    }();
    const std::size_t slots = (range->end - range->begin.load(std::memory_order_relaxed)) / SparseSlot;
    auto* const gpu_cached = gpu_cached_table.load(std::memory_order_acquire);
    std::size_t given = 0;
    for (std::uint64_t at = offset, end = offset + bytes; at < end;) {
        const std::size_t slot = static_cast<std::size_t>(at / SparseSlot);
        const std::uint64_t slot_end = std::min<std::uint64_t>(end, (at / SparseSlot + 1) * SparseSlot);
        if (slot >= slots) break;
        const bool gpu_holds = gpu_cached != nullptr && slot < gpu_cached_slots &&
                               gpu_cached[slot].load(std::memory_order_acquire) > 0;
        if (!gpu_holds || gpu_too) {
            const bool whole = at % SparseSlot == 0 && slot_end - at == SparseSlot;
            LockSlot(*range, slot);
            const std::uint8_t state = SlotState(*range, slot);
            if (whole) SettleEnd(*range, slot);
            if (whole && SlotPinned(slot)) {
                ZeroPinnedSlot(*range, slot);
                UnlockSlot(*range, slot, state);
            } else if (whole) {
                if (state != SlotZero) {
                    ReturnSlot(*range, slot);
                    counters.returns_free.fetch_add(1, std::memory_order_relaxed);
                    given += SparseSlot;
                }
                UnlockSlot(*range, slot, SlotZero);
            } else {
                if (state == SlotOwn && ZeroFreedParts()) {
                    std::memset(reinterpret_cast<void*>(SlotAddress(*range, slot) + at % SparseSlot), 0,
                                static_cast<std::size_t>(slot_end - at));
                    freed_part_bytes.fetch_add(slot_end - at, std::memory_order_relaxed);
                    given += static_cast<std::size_t>(slot_end - at);
                }
                UnlockSlot(*range, slot, state);
            }
        }
        at = slot_end;
    }
    return given;
}

// (EglantinePS5) How many 4 KiB pages of each slot the guest's kernel has handed out (its page heaps: KPageHeap::HandOut and Free, under
// their pool's lock). Only for GuestMemorySplit's line: nothing is given back or kept by it. The first free of a session, a pool's
// whole range, puts its slots to 0.
std::array<std::atomic<std::uint16_t>, 16384> slot_pages_in_use{};
void GuestMemoryInUse(std::uint64_t offset, std::size_t bytes, bool in_use) noexcept {
    for (std::uint64_t at = offset, end = offset + bytes; at < end;) {
        const std::uint64_t slot = at / SparseSlot, slot_end = std::min<std::uint64_t>(end, (slot + 1) * SparseSlot);
        if (slot >= slot_pages_in_use.size()) return;
        const auto pages = static_cast<std::uint16_t>((slot_end - at) / 4096);
        auto& count = slot_pages_in_use[slot];
        if (in_use) {
            count.fetch_add(pages, std::memory_order_relaxed);
        } else {
            std::uint16_t was = count.load(std::memory_order_relaxed);
            while (!count.compare_exchange_weak(was, was > pages ? static_cast<std::uint16_t>(was - pages) : std::uint16_t{0},
                                                std::memory_order_relaxed)) {
            }
        }
        at = slot_end;
    }
}
// The memory held, by what the guest's kernel has in use of it (the memory report, EDEN_GUEST_SPLIT; MiB). A slot is held whole (or, Fine,
// its pages that are not zero) for any one page in use, so "not in use" is what the placement of the pages costs. "spread" is
// all slots with a page in use, whatever holds them now: what the memory would be with nothing packed or left out.
void GuestMemorySplit(char* line, std::size_t size) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (size == 0) return;
    line[0] = 0;
    if (range == nullptr || range->state == nullptr) return;
    constexpr std::size_t All = SparseSlot / 4096;
    const std::size_t slots = std::min((range->end - range->begin.load(std::memory_order_relaxed)) / SparseSlot, slot_pages_in_use.size());
    std::size_t in_use = 0, spread = 0, whole = 0, whole_used = 0, pinned = 0, pinned_used = 0, empty = 0, pinned_empty = 0;
    std::size_t fine = 0, fine_kept = 0, fine_used = 0, packed = 0, packed_used = 0, zero_used = 0, full[4] = {};
    for (std::size_t slot = 0; slot < slots; ++slot) {
        const std::size_t used = std::min<std::size_t>(slot_pages_in_use[slot].load(std::memory_order_relaxed), All);
        const std::uint8_t state = SlotState(*range, slot);
        in_use += used, spread += used != 0;
        if (state == SlotZero) zero_used += used;
        else if (state == SlotFine) ++fine, fine_kept += FineKept(*range, slot) * (FinePage / 4096), fine_used += used;
        else if (state == SlotPacked) ++packed, packed_used += used;
        else {
            ++whole, whole_used += used, empty += used == 0;
            if (used != 0) ++full[(used - 1) * 4 / All];
            if (SlotPinned(slot)) ++pinned, pinned_used += used, pinned_empty += used == 0;
        }
    }
    const auto mib = [](std::size_t pages) { return pages >> 8; };
    std::snprintf(line, size,
        "EDEN_GUEST_SPLIT in use=%zu spread=%zu | slots held whole=%zu of it in use=%zu not in use=%zu (slots with none=%zu; pinned=%zu "
        "not in use=%zu with none=%zu) by how full: quarter=%zu half=%zu three=%zu full=%zu | fine held=%zu in use=%zu | "
        "packed=%zu in use=%zu | in use, no memory=%zu (MiB)\n",
        mib(in_use), spread * 2, whole * 2, mib(whole_used), mib(whole * All - whole_used), empty * 2, pinned * 2,
        mib(pinned * All - pinned_used), pinned_empty * 2, full[0] * 2, full[1] * 2, full[2] * 2, full[3] * 2, mib(fine_kept),
        mib(fine_used), packed * 2, mib(packed_used), mib(zero_used));
}

// (EglantinePS5) Slots pinned by the GPU's views now (each 2 MiB, never packed, idled or swapped).
std::size_t GuestPinnedSlots() noexcept {
    auto* const pins = view_pins.load(std::memory_order_acquire);
    std::size_t n = 0;
    for (std::size_t i = 0; pins != nullptr && i < view_pin_slots; ++i) n += pins[i].load(std::memory_order_relaxed) != 0;
    return n;
}
// Host memory behind [offset, offset + bytes) of the guest's memory (the memory report splits it
// by the guest kernel's pools). Whole slots count 2 MiB, Fine slots their kept pages.
std::size_t GuestMemoryHeldIn(std::uint64_t offset, std::size_t bytes) noexcept {
    SparseRange* const range = guest_range.load(std::memory_order_acquire);
    if (range == nullptr || range->state == nullptr || bytes == 0) return 0;
    const std::size_t slots = (range->end - range->begin.load(std::memory_order_relaxed)) / SparseSlot;
    std::size_t held = 0;
    const std::size_t last = std::min<std::size_t>(slots, (offset + bytes + SparseSlot - 1) / SparseSlot);
    for (std::size_t slot = static_cast<std::size_t>(offset / SparseSlot); slot < last; ++slot) {
        const auto state = SlotState(*range, slot);
        if (state == SlotOwn || state == SlotShared || state == SlotIdle || state == SlotClean || state == SlotHoled) held += SparseSlot;
        else if (state == SlotFine) held += FineKept(*range, slot) * FinePage;
    }
    return held;
}


