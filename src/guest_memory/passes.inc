// SPDX-License-Identifier: GPL-3.0-or-later
// passes.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The scanner's passes over all slots: which are cold (ColdPass), the asset store (AssetPass), packing (PackPass), the whole of it (ScanPass); the reports.
// Owns: each slot's times: last write seen, idle since, how often touched.
// Lock: pack_mutex for a pass, given up between slots to a request for memory (PackYield); each slot's lock is tried.
// Called by: the scanner's thread (service.inc). ServiceReport and MeasureFinePages also at a session's end.

// ---- Research: how much of the held memory is unwritten for a while, and how it compresses ----
// EDEN_CRAM_COLD_REPORT=1: every pass hashes every 64th word of each Own slot; a slot whose hash
// stays the same is counted as unwritten for that many passes (reads are not seen). Up to
// ColdSamples slots unwritten for ColdSeconds are compressed with LZ4 per pass, to estimate
// what compressing them would give back. Measurement only: nothing changes in the slots.
bool ColdReport() noexcept {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_CRAM_COLD_REPORT");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}
constexpr std::size_t ColdSamples = 24;
std::size_t ColdSecondsNow() noexcept {
    static const std::size_t seconds = EnvOr("EDEN_CRAM_PACK_COLD_S", 30);
    return seconds;
}
#define ColdSeconds ColdSecondsNow()
std::uint32_t ColdNow() noexcept {
    return static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
std::size_t cold_rotor = 0;
std::atomic<std::uint64_t> cold_1{0}, cold_3{0}, cold_6{0}, cold_own{0}, cold_zero{0}, cold_zero_old{0};
// Diagnostic (a racing game leak): every 64th word of the slot is zero.
bool ColdLooksZero(std::uintptr_t at) noexcept {
    const auto* word = reinterpret_cast<const volatile std::uint64_t*>(at);
    for (std::size_t i = 0; i < SparseSlot / 8; i += 64)
        if (word[i] != 0) return false;
    return true;
}
std::atomic<std::uint64_t> cold_sampled_bytes{0}, cold_compressed_bytes{0}, cold_compress_ns{0};

std::uint64_t ColdHash(std::uintptr_t at) noexcept {
    const auto* word = reinterpret_cast<const volatile std::uint64_t*>(at);
    std::uint64_t hash = 0;
    for (std::size_t i = 0; i < SparseSlot / 8; i += 64) hash = Mix(hash, word[i]);
    return hash;
}

void PackPass(SparseRange& range, std::size_t slots, std::vector<std::size_t>& candidates) noexcept;

// A slot is probed (made Idle) when nothing has written it for ProbeColdSeconds (its sampled hash
// stood still that long; a Clean slot cannot have been written) and the time it is left alone after
// a touch has run out. Slots being written are never probed: they would only fault, and a slot
// with no access is one the system cannot read or write on the app's behalf (a file write from a
// guest buffer would fail), which memory in use must not risk. pack_mutex held.
std::size_t ProbeColdSeconds() noexcept {
    static const std::size_t seconds = EnvOr("EDEN_CRAM_PROBE_COLD_S", 8);
    return seconds;
}
bool ProbeSlot(SparseRange& range, std::size_t slot, std::uint32_t now) noexcept {
    const std::uint8_t state = SlotState(range, slot);
    if (state != SlotOwn && state != SlotClean) return false;
    if (state == SlotOwn && now - cold_since[slot] < ProbeColdSeconds()) return false;
    // Left alone after a touch for 5 s, twice as long each time, 40 s at most. It was 320 s: eight
    // minutes into a racing game session most slots had been touched six times and were looked
    // at once in five minutes; requests that needed 400 MiB found 350 MiB of Idle slots, while
    // 1.5 GB of the game's memory had not been written for a minute. A probe that is touched costs
    // one fault (0.1 ms).
    if (now - touch_since[slot].load(std::memory_order_relaxed) <
        (IdleBackoff() << std::min<unsigned>(touch_times[slot].load(std::memory_order_relaxed), 3)))
        return false;
    // (EglantinePS5) Never memory the GPU reads: GpuKeepsSlot, looked at again under the lock.
    if (GpuKeepsSlot(slot) || !TryLockSlot(range, slot)) return false;
    const std::uint8_t locked = SlotState(range, slot);
    const bool made = (locked == SlotOwn || locked == SlotClean) && !GpuKeepsSlot(slot) && MakeIdle(range, slot, now);
    UnlockSlot(range, slot, made ? SlotIdle : locked);
    return made;
}
// When memory was refused: how long a slot must have been Idle before it may be taken. Shorter than
// for the scanner's own passes (IdleSeconds): the allocation that gets nothing ends the session.
std::size_t UrgentIdleSeconds() noexcept {
    static const std::size_t seconds = EnvOr("EDEN_CRAM_URGENT_IDLE_S", 2);
    return seconds;
}


// Diagnostic: the zero block (every untouched slot shows it, and the sparse tables' unused parts) must
// stay zero. Written through a mapping that should not allow it, every untouched slot of the game
// would read that garbage. Checked each pass through a read-only view of its own.
std::atomic<std::uint64_t> zero_block_dirty{0};
void CheckZeroBlock() noexcept {
#ifdef PS5_NATIVE
    static const volatile std::uint64_t* view = []() -> const volatile std::uint64_t* {
        void* at = reinterpret_cast<void*>(cpu_mapping_hint);
        if (zero_block < 0 || sceKernelMapDirectMemory(&at, SparseSlot, PROT_READ, 0, zero_block, SparseSlot) != 0)
            return nullptr;
        return static_cast<const volatile std::uint64_t*>(at);
    }();
    if (view == nullptr) return;
    for (std::size_t i = 0; i < SparseSlot / 8; i += 8)
        if (view[i] != 0) {
            if (zero_block_dirty.fetch_add(1, std::memory_order_relaxed) < 4) {
                char line[160];
                const int n = std::snprintf(line, sizeof(line), "EDEN_CRAM_ZERO_BLOCK written: word %zu is %#llx\n", i,
                                            (unsigned long long)view[i]);
                if (n > 0) Report(line);
            }
            return;
        }
#endif
}

#if defined(PS5_NATIVE) && !defined(__linux__)
extern "C" int pthread_getname_np(pthread_t, char*, std::size_t);
#endif
void CountUnpacker(std::size_t slot) noexcept {
    char name[64] = "?"; // (as in SwapThreadClass)
#ifdef PS5_NATIVE
    (void)pthread_getname_np(pthread_self(), name, sizeof(name));
#endif
    name[sizeof(name) - 1] = 0;
    if ((std::strcmp(name, "GPU") == 0 || std::strcmp(name, "GPUBack") == 0) && gpu_touched != nullptr &&
        slot < gpu_cached_slots && gpu_touched[slot].exchange(1, std::memory_order_acq_rel) == 0)
        pack_gpu_marked.fetch_add(1, std::memory_order_relaxed);
    Spin(unpackers_lock);
    for (auto& entry : unpackers) {
        if (entry.name[0] == 0) std::memcpy(entry.name, name, sizeof(name));
        if (std::strcmp(entry.name, name) == 0) {
            entry.count.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    unpackers_lock.clear(std::memory_order_release);
}
void ReportUnpackers() noexcept {
    char line[512];
    int length = std::snprintf(line, sizeof(line), "EDEN_CRAM_UNPACKERS");
    for (auto& entry : unpackers) {
        if (entry.name[0] == 0 || length <= 0 || length >= static_cast<int>(sizeof(line)) - 40) break;
        length += std::snprintf(line + length, sizeof(line) - length, " %s=%u", entry.name,
                                entry.count.load(std::memory_order_relaxed));
    }
    if (length > 0 && length < static_cast<int>(sizeof(line)) - 1) {
        line[length] = '\n';
        line[length + 1] = 0;
        Report(line);
    }
}

std::size_t AssetQuietSeconds() noexcept {
    static const std::size_t seconds = EnvOr("EDEN_ASSET_QUIET_S", 30);
    return seconds;
}
void ColdPass(SparseRange& range, std::size_t slots) noexcept {
    CheckZeroBlock();
    const std::lock_guard pack_lock{pack_mutex};
    holding_pack = true;
    PackHeldBy("the scanner's pass");
    struct Held { ~Held() { holding_pack = false; pack_held_since.store(0, std::memory_order_relaxed); } } held;
    // Room made once: a pass allocates nothing (the heap may be out of memory when it runs).
    static std::vector<std::size_t> candidates;
    if (cold_hash.size() != slots) {
        cold_hash.assign(slots, 0);
        cold_since.assign(slots, ColdNow());
        candidates.clear();
        candidates.reserve(slots);
        pack_ready.reserve(slots);
    }
    candidates.clear();
    std::uint64_t own = 0, c1 = 0, c3 = 0, c6 = 0, zero = 0, zero_old = 0;
    const std::uint32_t now = ColdNow();
    const bool idle_mode = IdleEnabled() && PackEnabled() && idle_since != nullptr;
    const bool pool_short = idle_mode && !pack_refused.load(std::memory_order_relaxed) && PoolShortForPacking();
    std::size_t made_idle = 0;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        if ((slot & 15) == 0) PackYield(); // (EglantinePS5: a request for memory waiting goes first)
        const std::uint8_t state = SlotState(range, slot);
        if (state == SlotIdle) {
            // Untouched since it was made Idle (no hash: reading it would wake it).
            ++own;
            if (idle_mode && now - idle_since[slot] >= IdleSeconds()) candidates.push_back(slot);
            continue;
        }
        if (state != SlotOwn && state != SlotClean) {
            // (A slot in units keeps its hash here: UnitSweep, at the end of the pass, compares it.)
            if (const PackedSlot* const packed = packed_slots.load(std::memory_order_acquire);
                state == SlotPacked && packed != nullptr && packed[slot].units)
                continue;
            cold_since[slot] = now;
            cold_hash[slot] = 0;
            continue;
        }
        ++own;
        std::uint32_t age = 0;
        if (state == SlotOwn) {
            const std::uint64_t hash = ColdHash(SlotAddress(range, slot));
            // (A write that dropped the slot's copy in the swap store was counted there.)
            const bool noted = rewrite_noted != nullptr && rewrite_noted[slot].exchange(0, std::memory_order_relaxed) != 0;
            if (hash != cold_hash[slot]) {
                // Written again after a while unwritten: memory the game reuses (swap_rewritten).
                if (!noted && cold_hash[slot] != 0 && now - cold_since[slot] >= RecycleQuietSeconds) NoteRewritten(slot);
                cold_since[slot] = now;
                cold_hash[slot] = hash;
                if (pack_raw != nullptr) pack_raw[slot] = 0; // written: it may compress now
                if (unit_poor != nullptr) unit_poor[slot] = 0;
                if (swap_absent != nullptr) swap_absent[slot] = 0;
            }
            age = now - cold_since[slot];
            c1 += age >= 20;
            c3 += age >= 60;
            c6 += age >= 120;
        }
        // While the pool is short: no access for a while, to learn whether anything touches it. With
        // the asset store, a slot the GPU's caches hold that nothing has written for a while is
        // probed before then (AssetPass sends it if nothing touches it either).
        const bool asset_probe = idle_mode && AssetStoreOn() && state == SlotOwn && age >= AssetQuietSeconds() && GpuHolds(slot);
        if ((pool_short || asset_probe) && made_idle < IdlePerPass && ProbeSlot(range, slot, now)) {
            ++made_idle;
            continue;
        }
        if (state != SlotOwn) continue;
        if (!idle_mode && age >= ColdSeconds) candidates.push_back(slot);
        if (ColdReport() && ColdLooksZero(SlotAddress(range, slot))) {
            ++zero;
            zero_old += age >= 60;
        }
    }
    cold_zero.store(zero, std::memory_order_relaxed);
    cold_zero_old.store(zero_old, std::memory_order_relaxed);
    cold_own.store(own, std::memory_order_relaxed);
    cold_1.store(c1, std::memory_order_relaxed);
    cold_3.store(c3, std::memory_order_relaxed);
    cold_6.store(c6, std::memory_order_relaxed);
    if (PackEnabled()) PackPass(range, slots, candidates);
    if (!ColdReport()) return;
    const auto start = std::chrono::steady_clock::now();
    const bool can_compress = &::Common::Compression::CompressDataLZ4 != nullptr;
    for (std::size_t i = 0; can_compress && i < std::min(ColdSamples, candidates.size()); ++i) {
        const std::size_t slot = candidates[(cold_rotor + i * 7919) % candidates.size()];
        if (SlotState(range, slot) != SlotOwn) continue; // packed meanwhile: a read would unpack it
        std::vector<std::uint8_t> copy(SparseSlot);
        std::memcpy(copy.data(), reinterpret_cast<const void*>(SlotAddress(range, slot)), SparseSlot);
        const auto packed = ::Common::Compression::CompressDataLZ4(copy.data(), copy.size());
        cold_sampled_bytes.fetch_add(SparseSlot, std::memory_order_relaxed);
        cold_compressed_bytes.fetch_add(packed.empty() ? SparseSlot : packed.size(), std::memory_order_relaxed);
    }
    cold_rotor += ColdSamples;
    cold_compress_ns.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
    const std::uint64_t sampled = cold_sampled_bytes.load(std::memory_order_relaxed);
    char line[400];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM_COLD own=%lluMiB unwritten_20s=%lluMiB unwritten_60s=%lluMiB unwritten_120s=%lluMiB "
        "lz4_sampled=%lluMiB lz4_ratio=%.3f lz4_ms=%llu zero_sampled=%lluMiB zero_unwritten_60s=%lluMiB\n",
        (unsigned long long)(own * 2), (unsigned long long)(c1 * 2), (unsigned long long)(c3 * 2),
        (unsigned long long)(c6 * 2), (unsigned long long)(sampled >> 20),
        sampled ? double(cold_compressed_bytes.load(std::memory_order_relaxed)) / double(sampled) : 0.0,
        (unsigned long long)(cold_compress_ns.load(std::memory_order_relaxed) / 1000000),
        (unsigned long long)(cold_zero.load(std::memory_order_relaxed) * 2),
        (unsigned long long)(cold_zero_old.load(std::memory_order_relaxed) * 2));
    if (length > 0) Report(line);
}

#ifdef PS5_NATIVE
// EDEN_CRAM_STORE_TIGHT=1 (default 0): the blocks at most 7/8 full move too, the emptiest first and 48 MiB of data a pass, as soon as an
// eighth of the store is empty space. With EDEN_CRAM_PIN_UNITS most slots' pieces are made anew again and again as units join them, and
// blocks stayed two thirds full: 802 MiB held 519 (run 389c).
bool StoreTightOn() noexcept {
    static const bool on = EnvOr("EDEN_CRAM_STORE_TIGHT", StoreTightDefault) != 0;
    return on && WasteOn();
}
bool* StoreLeaving(std::size_t held, std::size_t live) noexcept { // the blocks to empty, or null: not enough to gain
    static bool leaving[StoreBlocks];
    static std::uint16_t order[StoreBlocks];
    static std::uint32_t size[StoreBlocks];
    if (held < live + std::max<std::size_t>(std::size_t{24} << 20, live / 8)) return nullptr;
    std::memset(leaving, 0, sizeof(leaving));
    std::size_t count = 0, bytes = 0, chosen = 0;
    for (std::size_t i = 0; i < StoreBlocks; ++i) {
        if (store_physical[i] < 0 || i == store_current) continue;
        size[i] = store_live[i].load(std::memory_order_relaxed);
        if (size[i] != 0 && std::uint64_t{size[i]} * 8 <= StoreBlock * 7) order[count++] = static_cast<std::uint16_t>(i);
    }
    std::sort(order, order + count, [](std::uint16_t a, std::uint16_t b) { return size[a] < size[b]; });
    for (; chosen < count && bytes + size[order[chosen]] <= std::size_t{48} << 20; ++chosen) {
        leaving[order[chosen]] = true;
        bytes += size[order[chosen]];
    }
    return chosen * StoreBlock >= bytes + 3 * StoreBlock ? leaving : nullptr;
}
// The packed store's blocks are filled one after another, and a block goes back only when all of
// its data did. Slots are unpacked in no order, so blocks stay held for the little that is left in
// them: ten minutes into a racing game session (3,900 slots packed, 2,700 unpacked again) the
// store held 544 MiB of blocks for 282 MiB of data. When 64 MiB or more of the store is such empty
// space, the data in blocks less than half full moves to the block being filled (a copy under the
// slot's lock; the slot stays Packed), and the emptied blocks go back. pack_mutex held.
std::atomic<std::uint64_t> store_compacted{0};
void StoreCompact(SparseRange& range, std::size_t slots) noexcept {
    PackedSlot* const table = packed_slots.load(std::memory_order_acquire);
    const std::size_t held = store_held.load(std::memory_order_relaxed) + store_units_held.load(std::memory_order_relaxed);
    const std::size_t live = static_cast<std::size_t>(packed_bytes.load(std::memory_order_relaxed));
    static const bool on = EnvOr("EDEN_CRAM_STORE_COMPACT", 1) != 0;
    if (!on || table == nullptr || store_base == 0) return;
    const bool* const leaving = StoreTightOn() ? StoreLeaving(held, live) : nullptr;
    if (StoreTightOn() ? leaving == nullptr : held < live + (std::size_t{64} << 20)) return;
    std::size_t moved = 0;
    for (std::size_t slot = 0; slot < slots && moved < (std::size_t{128} << 20); ++slot) {
        if (SlotState(range, slot) != SlotPacked) continue;
        void* const data = table[slot].data; // (looked at again under the slot's lock)
        if (data == nullptr) continue;        // in the swap store
        const std::size_t block = (reinterpret_cast<std::uintptr_t>(data) - store_base) / StoreBlock;
        if (leaving != nullptr && pack_waiters.load(std::memory_order_acquire) != 0) break; // (a request for memory goes first)
        if (block == store_current || (leaving != nullptr ? !leaving[block] : store_live[block].load(std::memory_order_relaxed) * 2 > StoreBlock)) continue;
        if (!TryLockSlot(range, slot)) continue; // (a fault handler has it: TryLockSlot)
        const std::uint8_t state = SlotState(range, slot);
        bool room = true;
        if (state == SlotPacked && table[slot].data == data) {
            const std::uint32_t size = table[slot].size;
            void* const fresh = StoreAlloc(size, nullptr);
            room = fresh != nullptr;
            if (room) {
                std::memcpy(fresh, data, size);
                table[slot].data = fresh;
                StoreRelease(data, size);
                moved += size;
            }
        }
        UnlockSlot(range, slot, state);
        if (!room) break; // the pool has no block for the store now
    }
    if (moved != 0) {
        store_compacted.fetch_add(moved, std::memory_order_relaxed);
        StoreReclaim();
    }
}
#endif

std::uint64_t StoreMoved() noexcept {
#ifdef PS5_NATIVE
    return store_compacted.load(std::memory_order_relaxed);
#else
    return 0;
#endif
}

// The asset store's pass (pack_mutex held): Idle slots the GPU's caches hold go to it, the longest
// idle first, up to EDEN_ASSET_PASS_MIB a pass, short pool or not. A slot whose units the store has
// costs no write; a new one comes out of the swap budget (its part not kept for failed allocations).
void AssetPass(SparseRange& range, const std::vector<std::size_t>& candidates) noexcept {
    if (!AssetStoreOn() || !IdleEnabled() || idle_since == nullptr || candidates.empty()) return;
    if (!SwapStart() || asset_store_fd < 0) return;
    static const std::size_t per_pass = std::max<std::size_t>(EnvOr("EDEN_ASSET_PASS_MIB", 128) / (SparseSlot >> 20), 1);
    static std::vector<std::size_t> ready;
    ready.clear();
    for (const std::size_t slot : candidates)
        if (GpuHolds(slot) && SlotState(range, slot) == SlotIdle) ready.push_back(slot);
    if (ready.empty()) return;
    SwapRoom();
    // Ahead of need, only into the asset store: never the swap store's writes before memory is short.
    if (asset_count + SwapUnits > asset_limit) return;
    std::sort(ready.begin(), ready.end(), [](std::size_t a, std::size_t b) { return idle_since[a] < idle_since[b]; });
    const std::uint32_t now = ColdNow();
    std::size_t sent = 0;
    for (const std::size_t slot : ready) {
        if (sent >= per_pass) break;
        swap_refused = false;
        if (PackSlot(range, slot, Swap::Yes)) {
            ++sent;
            cold_since[slot] = now;
            asset_slots_sent.fetch_add(1, std::memory_order_relaxed);
        }
        if (swap_refused || asset_count + SwapUnits > asset_limit) break; // the budget or the store's room: the next pass
    }
}

void PackPass(SparseRange& range, std::size_t slots, std::vector<std::size_t>& candidates) noexcept {
#ifdef PS5_NATIVE
    StoreReclaim();
    StoreCompact(range, slots);
#endif
    if (packed_slots.load(std::memory_order_acquire) == nullptr) {
        auto* table = new (std::nothrow) PackedSlot[slots]();
        if (table == nullptr) return;
        if (gpu_touched == nullptr) {
            gpu_touched = new (std::nothrow) std::atomic<std::uint8_t>[slots]();
            if (gpu_cached_slots == 0) gpu_cached_slots = slots;
        }
        if (PackKeep()) {
            pack_kept = new (std::nothrow) std::int64_t[slots];
            if (pack_kept != nullptr)
                for (std::size_t i = 0; i < slots; ++i) pack_kept[i] = -1;
        }
        if (idle_since == nullptr && IdleEnabled()) {
            auto* since = new (std::nothrow) std::uint32_t[slots]();
            auto* touched = new (std::nothrow) std::atomic<std::uint32_t>[slots]();
            auto* times = new (std::nothrow) std::atomic<std::uint8_t>[slots]();
            if (since != nullptr && touched != nullptr && times != nullptr) {
                touch_times = times;
                touch_since = touched;
                idle_since = since;
            }
        }
        if (pack_raw == nullptr) pack_raw = new (std::nothrow) std::uint8_t[slots]();
        if (swap_absent == nullptr) swap_absent = new (std::nothrow) std::uint8_t[slots]();
        if (swap_units == nullptr) {
            swap_units = new (std::nothrow) std::uint32_t[slots * SwapUnits]();
            swap_ref_slots = swap_units != nullptr ? slots : 0; // (EglantinePS5: SwapReclaim reads that many slots' records)
        }
        if (swap_rewritten == nullptr) swap_rewritten = new (std::nothrow) std::atomic<std::uint8_t>[slots]();
        if (rewrite_noted == nullptr) rewrite_noted = new (std::nothrow) std::atomic<std::uint8_t>[slots]();
        if (swap_age_class == nullptr) swap_age_class = new (std::nothrow) std::uint8_t[slots]();
        MakeSlotTables(slots); // (EglantinePS5: EDEN_SWAP_IN's slot_io, EDEN_SWAP_PREFETCH's marks)
#ifdef PS5_NATIVE
        // Slots in units ("Units"): their tables, the slabs' address space and zstd's contexts.
        if (UnitsWanted()) {
            if (unit_slots == nullptr) unit_slots = new (std::nothrow) UnitSlot[slots]();
            if (unit_bytes == nullptr) unit_bytes = new (std::nothrow) std::uint16_t[slots * SwapUnits]();
            if (unit_poor == nullptr) unit_poor = new (std::nothrow) std::uint8_t[slots]();
            if (unit_scratch == nullptr) unit_scratch = new (std::nothrow) std::uint8_t[SparseSlot];
            if (unit_stage == nullptr) unit_stage = new (std::nothrow) std::uint8_t[SparseSlot];
            (void)UnitZstdStart();
            (void)SlabStart();
        }
#endif
        packed_slots.store(table, std::memory_order_release);
        pack_times.assign(slots, 0);
        recover_order.reserve(slots);
        pack_scratch.resize(static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(SparseSlot))));
    }
    AssetPass(range, candidates);
    if (pack_refused.load(std::memory_order_relaxed) || !PoolShortForPacking()) return;
    // Device memory nothing is bound to goes back before any guest memory is packed.
    if (&eden_radv_private_radv_ps5_eden_trim != nullptr) (void)eden_radv_private_radv_ps5_eden_trim(std::uint64_t{512} << 20);
    // The pool is short: the swap store is opened (and what its storage has free looked at again).
    if (IdleEnabled() && idle_since != nullptr && SwapStart()) SwapRoom();
    // The longest idle first; without Idle slots the coldest, each needing ColdSeconds << (times packed) unwritten.
    const bool idle_mode = IdleEnabled() && idle_since != nullptr;
    const std::uint32_t now = ColdNow();
    std::vector<std::size_t>& ready = pack_ready;
    ready.clear();
    for (const std::size_t slot : candidates)
        if (idle_mode || now - cold_since[slot] >= (ColdSeconds << std::min<unsigned>(pack_times[slot], 4))) ready.push_back(slot);
    if (idle_mode) std::sort(ready.begin(), ready.end(), [](std::size_t a, std::size_t b) { return idle_since[a] < idle_since[b]; });
    else std::sort(ready.begin(), ready.end(), [](std::size_t a, std::size_t b) { return cold_since[a] < cold_since[b]; });
    // Into the packed store. What will not pack is left to the requests for memory (RecoverMemory),
    // which send it to the swap store when an allocation has failed.
    //
    // PS5_Lichii's pass sends it there itself, before any allocation fails (EDEN_SWAP_PASS=2 does
    // that here: slots never written again after a while unwritten with writes, inside the budget's
    // part that is not kept for failed allocations, the others only where the store has their bytes).
    // Its units are 64 KiB and what a touch brings back is one of them. Here a touch brings back 2 MiB,
    // and a racing game writes most of its memory again within minutes: of 824 slots the pass
    // wrote in a 22-minute session the game had written 711 again, the budget was spent on them
    // (1.9 GiB), and the load that then needed memory got none and ended the session; so did the
    // next session, after 29 minutes. An adventure game's memory stays as it is: of the 501 MiB one
    // session wrote there, the next found 480 again.
    // EDEN_SWAP_PASS=1: the pass sends only what costs no write, slots whose bytes the store holds.
    static const std::size_t pass_swaps = EnvOr("EDEN_SWAP_PASS", 0);
    std::size_t done = 0;
    bool dry = false; // the budget or the store's room said no in this pass
    for (const std::size_t slot : ready) {
        if (done >= PackPerPass) break;
        PackYield(); // (EglantinePS5: a request for memory waiting goes first)
        if (pack_times[slot] < 255) ++pack_times[slot];
        swap_refused = false;
        const Swap swap = pass_swaps == 0 ? Swap::No : pass_swaps >= 2 && Rewritten(slot) == 0 && !dry ? Swap::Yes : Swap::Reuse;
        if (PackSlot(range, slot, swap)) {
            ++done;
            cold_since[slot] = now;
        }
        dry = dry || swap_refused;
    }
#ifdef PS5_NATIVE
    // Slots in units: units still idle go, and those left alone for their time lose their access.
    swap_refused = false;
    (void)UnitSweep(range, now, IdleSeconds(), true, pass_swaps >= 2 && !dry ? SwapWrites::Budget : SwapWrites::None, 0);
#endif
    static const bool pass_log = EnvOr("EDEN_SWAP_LOG", 0) != 0;
    if (pass_log) {
        char line[240];
        const int length = std::snprintf(line, sizeof(line),
            "EDEN_SWAP_PASS free=%zuMiB packed=%zu store=%lluMiB written=%lluMiB found=%lluMiB tokens=%lldMiB\n",
            PoolFreePieces() >> 20, done, (unsigned long long)(std::uint64_t{swap_count} * SwapUnit >> 20),
            (unsigned long long)(swap_written.load(std::memory_order_relaxed) >> 20),
            (unsigned long long)(swap_found.load(std::memory_order_relaxed) * SwapUnit >> 20), (long long)(swap_tokens >> 20));
        if (length > 0) Report(line);
    }
}

void ScanPass(SparseRange& range) noexcept {
    const auto start = std::chrono::steady_clock::now();
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    std::vector<std::pair<std::uint64_t, std::size_t>> samples;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        if (SlotState(range, slot) != SlotOwn) continue;
        const std::uintptr_t at = SlotAddress(range, slot);
        if (AllZero(at)) { // a read without the lock: only a hint, checked again fenced
            if (ScanZero(range, slot)) counters.returns_scan.fetch_add(1, std::memory_order_relaxed);
        } else if (fine_requested.load(std::memory_order_relaxed) && ScanFine(range, slot)) {
            // now Fine
        } else if (dedup_requested.load(std::memory_order_relaxed)) {
            samples.emplace_back(SampleHash(at), slot);
        }
    }
    std::sort(samples.begin(), samples.end());
    for (std::size_t i = 0; i < samples.size();) {
        std::size_t j = i + 1;
        while (j < samples.size() && samples[j].first == samples[i].first) ++j;
        if (j - i > 1) {
            std::vector<std::pair<std::uint64_t, std::size_t>> full;
            for (std::size_t k = i; k < j; ++k)
                full.emplace_back(FullHash(SlotAddress(range, samples[k].second), SparseSlot), samples[k].second);
            std::sort(full.begin(), full.end());
            for (std::size_t a = 0; a < full.size();) {
                std::size_t b = a + 1;
                while (b < full.size() && full[b].first == full[a].first) {
                    (void)ScanShare(range, full[a].second, full[b].second);
                    ++b;
                }
                a = b;
            }
        }
        i = j;
    }
    if (ColdReport() || PackEnabled()) ColdPass(range, slots);
    counters.passes.fetch_add(1, std::memory_order_relaxed);
    counters.scan_ns.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
}

void AssetReport() noexcept {
    if (!AssetStoreOn()) return;
    char line[256];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_ASSET_STORE holds=%lluMiB carried=%lluMiB written=%lluMiB slots_sent=%llu limit=%lluMiB\n",
        (unsigned long long)(std::uint64_t{asset_count} * SwapUnit >> 20),
        (unsigned long long)(std::uint64_t{asset_carried} * SwapUnit >> 20),
        (unsigned long long)(asset_written.load(std::memory_order_relaxed) >> 20),
        (unsigned long long)asset_slots_sent.load(std::memory_order_relaxed),
        (unsigned long long)(std::uint64_t{asset_limit} * SwapUnit >> 20));
    if (length > 0) Report(line);
}

void PoolReserveReport(const char* when) noexcept; // (EglantinePS5) below: the pool reserve's line
void ServiceReport(SparseRange& range, const char* when) noexcept {
    AssetReport();
    PoolReserveReport(when);
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    std::size_t own = 0, shared = 0, fine = 0, fine_kept = 0, idle = 0, clean = 0, packed = 0, swapped_out = 0;
    std::size_t in_units = 0, units_here = 0, units_idle = 0, units_out = 0;
    std::size_t kinds[4] = {}; // slots that hold data, by how often they were written again (swap_rewritten)
    PackedSlot* const packed_table = packed_slots.load(std::memory_order_acquire);
    for (std::size_t slot = 0; slot < slots; ++slot) {
        const auto state = SlotState(range, slot);
        if (&range == guest_range.load(std::memory_order_acquire) &&
            (state == SlotOwn || state == SlotIdle || state == SlotClean || state == SlotPacked))
            ++kinds[std::min<unsigned>(Rewritten(slot), 3)];
        own += state == SlotOwn || state == SlotIdle || state == SlotClean || state == SlotHoled; // a block of its own, as Own
        idle += state == SlotIdle;
        clean += state == SlotClean;
        packed += state == SlotPacked;
        swapped_out += state == SlotPacked && packed_table != nullptr && packed_table[slot].swap != 0;
        if (state == SlotPacked && packed_table != nullptr && packed_table[slot].units && unit_slots != nullptr) {
            ++in_units;
            units_here += static_cast<std::size_t>(__builtin_popcount(unit_slots[slot].here));
            units_idle += static_cast<std::size_t>(__builtin_popcount(unit_slots[slot].idle));
            // (EglantinePS5) Its units in the store: out= counts slots sent whole, and with units (the default) there are none.
            if (swap_units != nullptr)
                for (std::size_t unit = 0; unit < SwapUnits; ++unit) units_out += StoreRecord(swap_units[slot * SwapUnits + unit]);
        }
        shared += state == SlotShared;
        if (state == SlotFine) {
            ++fine;
            fine_kept += FineKept(range, slot);
        }
    }
    char line[800];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM %s held=%zuMiB own=%zu shared=%zu zero=%zu faults=%llu promotions=%llu copies=%llu waits=%llu "
        "returns_clear=%llu returns_free=%llu returns_scan=%llu dedup=%llu reserve_used=%llu failures=%llu "
        "passes=%llu scan_ms=%llu fine=%zu fine_held=%zuMiB fined=%llu unfined=%llu fine_failures=%llu "
        "reserve=%zuMiB host_transferred=%lluMiB freed_parts=%llu freed_parts_cleared=%lluMiB gpu_zero_skipped=%lluMiB "
        "freed_deferred=%lluMiB deferred_cleared=%lluMiB deferred_handed_out=%lluMiB\n",
        when, guest_committed.load(std::memory_order_relaxed) >> 20, own, shared, slots - own - shared - fine - packed,
        (unsigned long long)counters.faults.load(), (unsigned long long)counters.promotions.load(),
        (unsigned long long)counters.copies.load(), (unsigned long long)counters.waits.load(),
        (unsigned long long)counters.returns_clear.load(), (unsigned long long)counters.returns_free.load(),
        (unsigned long long)counters.returns_scan.load(), (unsigned long long)counters.dedup.load(),
        (unsigned long long)counters.reserve_used.load(), (unsigned long long)counters.failures.load(),
        (unsigned long long)counters.passes.load(), (unsigned long long)(counters.scan_ns.load() / 1000000),
        fine, fine_kept * FinePage >> 20, (unsigned long long)counters.fined.load(),
        (unsigned long long)counters.unfined.load(), (unsigned long long)counters.fine_failures.load(),
        reserve_count.load(std::memory_order_relaxed) * (SparseSlot >> 20),
        (unsigned long long)counters.host_reserve_used.load() * (SparseSlot >> 20),
        (unsigned long long)freed_part_calls.load(), (unsigned long long)(freed_part_bytes.load() >> 20),
        (unsigned long long)(counters.gpu_zero_skipped.load() >> 20),
        (unsigned long long)(pending_marked_bytes.load() >> 20), (unsigned long long)(pending_cleared_bytes.load() >> 20),
        (unsigned long long)(pending_handed_bytes.load() >> 20));
    if (length > 0) Report(line);
    // Who wrote the slots that were promoted: the largest places (offsets in the app's image).
    struct Top { const WriterSite* site; std::uint64_t count; } top[10]{};
    for (const WriterSite& site : writer_sites) {
        const std::uint64_t count = site.count.load(std::memory_order_relaxed);
        if (site.key.load(std::memory_order_relaxed) == 0 || count <= top[9].count) continue;
        std::size_t place = 9;
        while (place > 0 && top[place - 1].count < count) {
            top[place] = top[place - 1];
            --place;
        }
        top[place] = {&site, count};
    }
    char writers[640];
    int used = std::snprintf(writers, sizeof(writers),
                             "EDEN_CRAM_WRITERS promotions by code of the app %llu, by other code %llu\n",
                             (unsigned long long)promotions_in_app_code.load(), (unsigned long long)promotions_elsewhere.load());
    if (used > 0) Report(writers);
    for (const Top& entry : top) {
        if (entry.count == 0) break;
        int length = std::snprintf(writers, sizeof(writers), "EDEN_CRAM_WRITER %llu:", (unsigned long long)entry.count);
        for (const std::uintptr_t pc : entry.site->pcs) {
            if (length > 0 && static_cast<std::size_t>(length) < sizeof(writers) - 24)
                length += std::snprintf(writers + length, sizeof(writers) - length, " %llx",
                                        (unsigned long long)(pc != 0 ? pc - 0x400000ull : 0));
        }
        if (length > 0 && static_cast<std::size_t>(length) < sizeof(writers) - 2) {
            writers[length++] = '\n';
            writers[length] = 0;
            Report(writers);
        }
    }
    if (PackEnabled()) {
        char pack_line[400];
        const int pack_length = std::snprintf(pack_line, sizeof(pack_line),
            "EDEN_CRAM_PACK %s packed=%lluMiB stored=%lluMiB store_held=%lluMiB store_moved=%lluMiB packs=%llu unpacks=%llu skips=%llu unpack_keep=%lluMiB"
            " kept_compared=%llu kept_differed=%llu zero_block_dirty=%llu gpu_skips=%llu gpu_marked=%llu\n", when,
            (unsigned long long)(packed_count.load(std::memory_order_relaxed) * (SparseSlot >> 20)),
            (unsigned long long)(packed_bytes.load(std::memory_order_relaxed) >> 20),
            (unsigned long long)(store_held.load(std::memory_order_relaxed) >> 20),
            (unsigned long long)(StoreMoved() >> 20),
            (unsigned long long)packs.load(std::memory_order_relaxed), (unsigned long long)unpacks.load(std::memory_order_relaxed),
            (unsigned long long)pack_skips.load(std::memory_order_relaxed), (unsigned long long)(unpack_keep_count.load(std::memory_order_relaxed) * 2),
            (unsigned long long)pack_keep_compared.load(std::memory_order_relaxed),
            (unsigned long long)pack_keep_differed.load(std::memory_order_relaxed),
            (unsigned long long)zero_block_dirty.load(std::memory_order_relaxed),
            (unsigned long long)pack_gpu_skips.load(std::memory_order_relaxed),
            (unsigned long long)pack_gpu_marked.load(std::memory_order_relaxed));
        if (pack_length > 0) Report(pack_line);
        // (EglantinePS5) The driver's requests answered without packing, and the scanner's pass letting
        // pack_mutex go to a waiting request (RecoverFast, PackYield)
        char fast_line[240];
        const int fast_length = std::snprintf(fast_line, sizeof(fast_line),
            "EDEN_CRAM_RECOVER %s fast=%llu (%llu whole) idle_blocks=%lluMiB pack_yields=%llu (%llu ms)\n", when,
            (unsigned long long)recover_fast_calls.load(std::memory_order_relaxed),
            (unsigned long long)recover_fast_whole.load(std::memory_order_relaxed),
            (unsigned long long)(recover_fast_bytes.load(std::memory_order_relaxed) >> 20),
            (unsigned long long)pack_yields.load(std::memory_order_relaxed),
            (unsigned long long)(pack_yield_ns.load(std::memory_order_relaxed) / 1000000));
        if (fast_length > 0) Report(fast_line);
        ReportUnpackers();
        // The swap store and the Idle slots. written: what this session added to the store (what
        // wears the storage); found: what went there without a write, its bytes being there already.
        const std::uint64_t reads = swap_reads.load(std::memory_order_relaxed);
        const std::uint64_t written = swap_written.load(std::memory_order_relaxed);
        const std::uint64_t writes = written / SwapUnit;
        char swap_line[640];
        const int swap_length = std::snprintf(swap_line, sizeof(swap_line),
            "EDEN_SWAP %s on=%d (%s) store=%lluMiB out=%zuMiB clean=%zuMiB written=%lluMiB found=%lluMiB zeroes=%lluMiB "
            "write_ms=%llu writes=%llu reused=%llu dirtied=%llu reads=%llu read_avg_us=%llu read_max_us=%llu denied_rate=%llu full=%llu "
            "absent=%llu idle_now=%zuMiB idled=%llu woken=%llu kept_free=%lluMiB/%llu last_resort=%llu late_reads=%llu/%llu units_out=%zuMiB store_reads=%llu/%lluMiB\n",
            when, swap_state.load(std::memory_order_relaxed) == 1 ? 1 : 0,
            swap_state.load(std::memory_order_relaxed) == 1 ? "ok" : swap_off_why.load(std::memory_order_acquire),
            (unsigned long long)(std::uint64_t{swap_count} * SwapUnit >> 20), swapped_out * (SparseSlot >> 20),
            clean * (SparseSlot >> 20), (unsigned long long)(written >> 20),
            (unsigned long long)(swap_found.load(std::memory_order_relaxed) * SwapUnit >> 20),
            (unsigned long long)(swap_zero_units.load(std::memory_order_relaxed) * SwapUnit >> 20),
            (unsigned long long)(swap_write_ns.load(std::memory_order_relaxed) / 1000000),
            (unsigned long long)swap_appends.load(std::memory_order_relaxed),
            (unsigned long long)swap_reused.load(std::memory_order_relaxed),
            (unsigned long long)swap_dirtied.load(std::memory_order_relaxed), (unsigned long long)reads,
            (unsigned long long)(reads ? swap_read_ns.load(std::memory_order_relaxed) / reads / 1000 : 0),
            (unsigned long long)(swap_read_max_ns.load(std::memory_order_relaxed) / 1000),
            (unsigned long long)swap_denied_rate.load(std::memory_order_relaxed),
            (unsigned long long)swap_full.load(std::memory_order_relaxed),
            (unsigned long long)swap_missed.load(std::memory_order_relaxed), idle * (SparseSlot >> 20),
            (unsigned long long)idled.load(std::memory_order_relaxed), (unsigned long long)idle_woken.load(std::memory_order_relaxed),
            (unsigned long long)(keeper_bytes.load(std::memory_order_relaxed) >> 20),
            (unsigned long long)keeper_calls.load(std::memory_order_relaxed),
            (unsigned long long)swap_last_resort.load(std::memory_order_relaxed),
            (unsigned long long)clean_late_reads.load(std::memory_order_relaxed),
            (unsigned long long)clean_refaults.load(std::memory_order_relaxed), units_out * SwapUnit >> 20,
            (unsigned long long)swap_in_preads.load(std::memory_order_relaxed),
            (unsigned long long)(swap_in_bytes.load(std::memory_order_relaxed) >> 20)); // (reads= counts whole slots only)
        if (swap_length > 0) Report(swap_line);
        // (EglantinePS5) EDEN_SWAP_REUSE: the store's slots written again once it is full. looks: times the store was
        // looked over; live/free: slots something referred to at the last look, and slots free now; rewritten: units
        // written over free slots (of `written`); found_free: free slots found by their bytes and taken back; no_run:
        // times enough slots were free but not in a row.
        char reuse_line[320];
        const int reuse_length = std::snprintf(reuse_line, sizeof(reuse_line),
            "EDEN_SWAP_REUSE %s on=%d looks=%llu look_max_us=%llu live=%lluMiB free=%lluMiB rewritten=%lluMiB found_free=%llu no_run=%llu\n",
            when, SwapReuseOn() ? 1 : 0, (unsigned long long)swap_looks.load(std::memory_order_relaxed),
            (unsigned long long)(swap_look_max_ns.load(std::memory_order_relaxed) / 1000),
            (unsigned long long)(swap_live_seen.load(std::memory_order_relaxed) * SwapUnit >> 20),
            (unsigned long long)(std::uint64_t{swap_free_count.load(std::memory_order_relaxed)} * SwapUnit >> 20),
            (unsigned long long)(swap_rewritten_units.load(std::memory_order_relaxed) * SwapUnit >> 20),
            (unsigned long long)swap_found_free.load(std::memory_order_relaxed),
            (unsigned long long)swap_no_run.load(std::memory_order_relaxed));
        if (reuse_length > 0) Report(reuse_line);
#ifdef PS5_NATIVE
        // Slots in units: how many, what their units hold in memory (and how much of it without
        // access), what the slabs hold for them, and what became of units so far.
        const std::uint64_t backs = unit_backs.load(std::memory_order_relaxed);
        const int unit_length = std::snprintf(swap_line, sizeof(swap_line),
            "EDEN_UNITS %s on=%d slots=%zu here=%zuMiB idle=%zuMiB slabs=%zuMiB made=%llu packed=%llu stayed=%llu "
            "backs=%llu back_avg_us=%llu zero_reads=%llu woken=%llu evicted=%llu moved=%llu whole=%llu\n",
            when, UnitsReady() ? 1 : 0, in_units, units_here * SwapUnit >> 20, units_idle * SwapUnit >> 20,
            slab_held.load(std::memory_order_relaxed) >> 20, (unsigned long long)unit_slots_made.load(std::memory_order_relaxed),
            (unsigned long long)unit_packed.load(std::memory_order_relaxed),
            (unsigned long long)unit_stayed.load(std::memory_order_relaxed), (unsigned long long)backs,
            (unsigned long long)(backs ? unit_back_ns.load(std::memory_order_relaxed) / backs / 1000 : 0),
            (unsigned long long)unit_zero_reads.load(std::memory_order_relaxed),
            (unsigned long long)unit_woken.load(std::memory_order_relaxed),
            (unsigned long long)unit_evicted.load(std::memory_order_relaxed),
            (unsigned long long)unit_moved.load(std::memory_order_relaxed),
            (unsigned long long)unit_whole.load(std::memory_order_relaxed));
        if (unit_length > 0) Report(swap_line);
        if (BorrowTarget() != 0) { // (EglantinePS5) blocks lent now; lent so far, made the slot's own, taken back
            char lent[160];
            const int lent_length = std::snprintf(lent, sizeof(lent), "EDEN_CRAM_BORROW %s now=%zuMiB of %zuMiB lent=%llu owned=%llu taken=%llu\n", when,
                                                  borrow_count.load(std::memory_order_relaxed) * 2, BorrowTarget() * 2,
                                                  (unsigned long long)borrow_made.load(std::memory_order_relaxed),
                                                  (unsigned long long)borrow_owned.load(std::memory_order_relaxed),
                                                  (unsigned long long)borrow_taken.load(std::memory_order_relaxed));
            if (lent_length > 0) Report(lent);
        }
#endif
        // Slots written by how long they had been unwritten (under 30 s, 60 s, 2, 5, 10 min, more)
        // and by how often they had been written again before (never, once, twice, more), with how
        // many of each a later write dropped; and the slots that hold data now, by the same count.
        const int ages_length = std::snprintf(swap_line, sizeof(swap_line),
            "EDEN_SWAP_AGES %s written=%u/%u/%u/%u/%u/%u dropped=%u/%u/%u/%u/%u/%u by_rewrites=%u/%u/%u/%u "
            "dropped=%u/%u/%u/%u slots=%zu/%zu/%zu/%zu\n", when,
            swap_age_written[0].load(), swap_age_written[1].load(), swap_age_written[2].load(), swap_age_written[3].load(),
            swap_age_written[4].load(), swap_age_written[5].load(), swap_age_dropped[0].load(), swap_age_dropped[1].load(),
            swap_age_dropped[2].load(), swap_age_dropped[3].load(), swap_age_dropped[4].load(), swap_age_dropped[5].load(),
            swap_kind_written[0].load(), swap_kind_written[1].load(), swap_kind_written[2].load(), swap_kind_written[3].load(),
            swap_kind_dropped[0].load(), swap_kind_dropped[1].load(), swap_kind_dropped[2].load(), swap_kind_dropped[3].load(),
            kinds[0], kinds[1], kinds[2], kinds[3]);
        if (ages_length > 0 && (writes != 0 || kinds[1] + kinds[2] + kinds[3] != 0)) Report(swap_line);
    }
}

// What finer slots would give: 16 KiB pages of the Own slots that hold only zeroes, and those that
// repeat another page (by a full hash). Read once, when the session ends.
void MeasureFinePages(SparseRange& range) noexcept {
    constexpr std::size_t Fine = 16384;
    const std::size_t slots = (range.end - range.begin.load(std::memory_order_relaxed)) / SparseSlot;
    std::vector<std::uint64_t> hashes;
    std::size_t pages = 0, zero = 0;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        if (SlotState(range, slot) != SlotOwn) continue;
        for (std::size_t offset = 0; offset < SparseSlot; offset += Fine) {
            const std::uintptr_t at = SlotAddress(range, slot) + offset;
            ++pages;
            const auto* word = reinterpret_cast<const volatile std::uint64_t*>(at);
            bool is_zero = true;
            for (std::size_t i = 0; i < Fine / 8 && is_zero; ++i) is_zero = word[i] == 0;
            if (is_zero) ++zero;
            else hashes.push_back(FullHash(at, Fine));
        }
    }
    std::sort(hashes.begin(), hashes.end());
    std::size_t repeats = 0;
    for (std::size_t i = 1; i < hashes.size(); ++i) repeats += hashes[i] == hashes[i - 1];
    char line[192];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_CRAM_FINE pages16k=%zu zero=%zu (%zuMiB) repeats=%zu (%zuMiB)\n", pages, zero, zero * Fine >> 20, repeats,
        repeats * Fine >> 20);
    if (length > 0) Report(line);
}

