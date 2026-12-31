// SPDX-License-Identifier: GPL-3.0-or-later
// swap_store.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// The swap store on the console's storage, its lower half: which places are free, the asset store, the files, timed reads and writes.
// Owns: the store's files and its map of places (Swap*, asset stores), the counts of who waited for a read (EDEN_SWAP_IN), the write job (swap_job).
// Lock: pack_mutex (scan.inc) for places and appends. Reads hold their slot's lock only.
// Called by: swap.inc, units.inc; the renderer's reads are noted from fault.inc (eden_guest_gpu_source).

// ---- Swap: slots that do not pack, in a store on the console's storage ----
// The packed store gives back what LZ4 saves, and nothing for a slot that does not compress: the
// textures, models and sound a game keeps in its own memory once the GPU has its copy. At a racing game
// race load thousands of such slots were looked at and left (skips=3456) while the pool
// ran out. With a store on the console's storage behind the packed store such a slot's block goes
// back too.
//
// The store is PS5_Lichii's (mihawk, codeberg.org/mihawk/PS5_Lichii: Ps5SwapOpen and Ps5SwapOut in
// src/common/host_memory.cpp there), and it is used as it is there, because the storage's flash
// wears with every byte written and this store writes few:
//   - <cache>/swap/store.bin is slots of 64 KiB, index.bin the hashes of their contents in slot
//     order. A slot is found by its contents: 64 KiB that are to go are hashed, looked up, and
//     compared byte for byte with the slot the hash names. What the store holds already costs no
//     write.
//   - Both files stay between sessions. A game's own data, loaded as it was the last time, is found
//     there again in every later session.
//   - A slot is never written twice, and the store only grows, up to EDEN_SWAP_MIB (512 MiB on the
//     PS5 now, and it starts over at every launch: EDEN_SWAP_START_OVER_EACH_LAUNCH). What a
//     session writes is what the store grew by.
//   - Writes are kept under 8 GiB an hour, with 1 GiB to start (EDEN_SWAP_RATE_MIB_HOUR,
//     EDEN_SWAP_BURST_MIB), and the store leaves EDEN_SWAP_KEEP_FREE_MIB of the storage free.
// Three things are not as there. A store with less than a quarter of its size left starts over at
// the next launch, once a day at most (SwapStart), where Lichii's takes nothing new once it is
// full. Slots go to it when an allocation has failed, not before (PackPass has why). And the budget
// is twice Lichii's (SwapStart has why).
// A slot of the guest's memory is 2 MiB here, where a unit is 64 KiB there. It goes as 32 units,
// each found or appended on its own, and a unit of zeroes takes no slot of the store.
// A request for memory after a failed allocation sends the slots nothing touches and that will not
// pack there (RecoverMemory); the scanner's pass can do so ahead of any, as Lichii's does (PackPass,
// EDEN_SWAP_PASS).
// Safe: a lookup compares bytes, so neither two contents with one hash nor an index that a power
// cut left ahead of its store can pass for a slot's data. A slot of the guest's memory is hashed
// whole when it goes and checked when it comes back (Lichii trusts the store there); data that does
// not come back as it was ends the session rather than reaching the game. A failed write leaves
// the slot as it was and ends swapping. Since no slot of the store is ever rewritten while a slot of
// the guest's memory refers to it (EglantinePS5: EDEN_SWAP_REUSE below; never at all before), a fault
// handler reads it without any lock against the one writer (the holder of pack_mutex).
// EDEN_SWAP=0 turns it off; it is off without storage access (no EDEN_SWAP_DIR).
constexpr std::size_t SwapUnit = 64 * 1024;                              // a slot of the store
constexpr std::size_t SwapUnits = SparseSlot / SwapUnit;                 // of them in a slot of the guest's memory
constexpr std::size_t SwapMaxSlots = (std::size_t{8} << 30) / SwapUnit;  // the store: 8 GiB at most
constexpr std::size_t SwapTableSize = SwapMaxSlots * 4;                  // (a power of two; both stores, half empty)
constexpr std::uint32_t SwapZeroUnit = 0xFFFFFFFFu;                      // a unit of zeroes: no slot of the store
int swap_store_fd = -1, swap_index_fd = -1;
std::atomic<int> swap_state{0}; // 0 not started, 1 on, 2 off
// The store's slots (pack_mutex held: one writer).
std::uint32_t swap_count = 0, swap_carried = 0; // held now; left by earlier sessions
std::uint32_t swap_cap = 0, swap_limit = 0;     // most it may hold (EDEN_SWAP_MIB); and with the storage's free space as it is
std::uint32_t* swap_table = nullptr;                            // slot + 1 by content hash, open addressing
std::uint64_t* swap_hashes = nullptr;                           // each slot's content hash
// Slots read back to be compared (SwapHeld): one, or the run after it once a second in a row is asked for.
std::uint8_t* swap_check = nullptr;
// A slot's new units, side by side for their one write (SwapOutSlot).
std::uint8_t* swap_gather = nullptr;
std::uint32_t swap_check_first = 0, swap_check_slots = 0, swap_check_last = 0xFFFFFFFFu;
// The budget (pack_mutex held).
std::int64_t swap_tokens = 0, swap_burst = 0, swap_rate = 0; // bytes; bytes a second
std::uint64_t swap_token_ns = 0, swap_keep_free = 0;
char swap_folder[448];
// (bytes appended this session; units appended, found in the store and of zeroes; 2 MiB slots read back)
std::atomic<std::uint64_t> swap_written{0}, swap_appended{0}, swap_found{0}, swap_zero_units{0}, swap_write_ns{0};
std::atomic<std::uint64_t> swap_appends{0}; // the writes those bytes went in (one for a slot's new units)
std::atomic<std::uint64_t> swap_reads{0}, swap_read_ns{0}, swap_read_max_ns{0};
// (slots of the guest's memory whose bytes the store has now, given up again without a write, dropped by a write)
std::atomic<std::uint64_t> swap_slots{0}, swap_reused{0}, swap_dirtied{0};
std::atomic<std::uint64_t> swap_denied_rate{0}, swap_full{0}, swap_missed{0};

std::uint64_t FullHash(std::uintptr_t at, std::size_t bytes) noexcept;
std::size_t EnvOr(const char* name, std::size_t fallback) noexcept;
bool PackKeep() noexcept;

// ---- The store's slots are written again (EglantinePS5; EDEN_SWAP_REUSE, default 1; 0: the store only appends) ----
// The store only appended, and with EDEN_SWAP_MIB's 512 MiB it was full 50 minutes into a 24 h soak of a racing game
// (soak4: store=512MiB written=512MiB reads=0 out=0MiB). From then on nothing that will not compress could give its
// block up: every request's last step (RecoverMemory steps 1 and 3), the pool reserve's last resort (KeepPoolReserve:
// 8-14 MiB a call before, under 1 after, the reserve at 0) and the waiting write's own request (WaitForBlock) found the
// store full (full=1264) with ~1 GiB of the guest's memory Idle, and a write of the guest's memory waited 1.9 s, three
// times in two minutes, for the one source left: a granule of the driver's, RADV_PS5_TRIM_QUARANTINE_MS (10 s) after
// its last image went. Yet what the store held was dead: the game had written over or given back nearly every slot it
// was sent for (this game maps and unmaps 150 GiB an hour), none was ever read back.
// So the store's size stays what it is (the file never grows past swap_limit: the user's rule), and once it has no room
// to append, new units go over slots of the store that no slot of the guest's memory refers to:
//   - SwapReclaim (pack_mutex held, as every writer of the store) looks at every record of every slot the store has
//     bytes of (a whole slot: PackedSlot::swap; a slot in units: its records that name a slot of the store) and marks the
//     rest free. References are only made under pack_mutex; a fault handler only drops them, and only after it has read
//     what they name (UnitBack, UnpackUnits, UnpackSlot), under its slot's lock. So a slot found free here has no reader
//     now and can get none: the readers still need no lock against the writer.
//   - A free slot keeps its bytes until it is written over, and is still found by them (SwapFind takes it back: free no
//     more). Its place in the lookup table stays when it is written over; the hash no longer matches, and the table is
//     made anew at the next look.
//   - New units still go in one write, side by side: a run of free slots that long is needed (no_run counts the times
//     there was none; the units of a slot went together and are dropped together).
// A look is made when a slot is to be written and the store has neither room to append one nor a free run for one, not
// more often than every EDEN_SWAP_REUSE_EVERY_MS (200). The budget (EDEN_SWAP_BURST_MIB, EDEN_SWAP_RATE_MIB_HOUR) still
// bounds what is written. EDEN_SWAP_REUSE line with the scanner's report.
constexpr std::uint32_t SwapNoRun = 0xFFFFFFFFu;
std::uint64_t swap_free[SwapMaxSlots / 64];                // (pack_mutex) bit: no slot of the guest's memory refers to it
std::uint32_t swap_free_cursor = 0, swap_stale = 0;        // (pack_mutex) where the last run ended; table entries of slots written over
std::uint64_t swap_look_ns = 0;                            // (pack_mutex) when SwapReclaim last looked
std::size_t swap_ref_slots = 0;                            // slots of the guest's range swap_units has records for
const std::uint32_t* swap_check_roots = nullptr;           // (the host's check: records that refer to the store, as a slot's would)
std::size_t swap_check_root_count = 0;
std::atomic<std::uint32_t> swap_free_count{0};
std::atomic<std::uint64_t> swap_looks{0}, swap_look_max_ns{0}, swap_live_seen{0}, swap_rewritten_units{0}, swap_found_free{0}, swap_no_run{0};
bool SwapReuseOn() noexcept {
#ifdef PS5_NATIVE
    static const bool on = EnvOr("EDEN_SWAP_REUSE", 1) != 0;
    return on;
#else
    return EnvOr("EDEN_SWAP_REUSE", 1) != 0; // (the host's check switches it between its sessions)
#endif
}
bool SwapSlotFree(std::uint32_t slot) noexcept { return (swap_free[slot >> 6] >> (slot & 63) & 1) != 0; }
void SwapSlotTaken(std::uint32_t slot) noexcept {
    swap_free[slot >> 6] &= ~(std::uint64_t{1} << (slot & 63));
    swap_free_count.fetch_sub(1, std::memory_order_relaxed);
}
void SwapMakeRoom() noexcept;

// ---- The asset store (on; EDEN_ASSET_STORE=0 turns it off) ----
// The guest's copy of what the GPU's caches hold (a texture the driver has its own copy of, in a
// format the console's GPU reads; a model's vertices and indices) is the same in every session: the
// game loads it from its files. Such a slot is what this store is for. Its files (assets.bin and
// assets_index.bin, beside the swap store's) are the swap store's format and are found the same way,
// by contents, but never start over: a unit of a game's data is written once, the first time it
// goes, and found again in every later session. A slot goes here when the GPU's caches hold any of
// its pages as it is packed (PackSlot) or its units go (UnitsEvict); and such a slot goes once
// nothing has touched it for EDEN_ASSET_QUIET_S, before the pool is short (AssetPass), so that the
// game's copy is not in memory beside the GPU's when the next track loads. The store holds
// EDEN_ASSET_STORE_MIB at most (4 GiB), and takes nothing more once full (what it holds is still
// found). Its writes come out of the swap store's budget.
//
// Its slots' ids follow the swap store's (AssetBase + its slot), so a unit's record and the lookup
// table are the swap store's own; the id says which files to read.
constexpr std::uint32_t AssetBase = static_cast<std::uint32_t>(SwapMaxSlots);
constexpr std::size_t AssetMaxSlots = SwapMaxSlots;
int asset_store_fd = -1, asset_index_fd = -1;
std::uint32_t asset_count = 0, asset_carried = 0, asset_limit = 0; // (pack_mutex held)
std::uint64_t* asset_hashes = nullptr;
bool swap_append_asset = false; // (pack_mutex held) the slot being sent goes to the asset store
std::atomic<std::uint64_t> asset_written{0}, asset_found{0}, asset_slots_sent{0};
bool AssetStoreOn() noexcept {
    static const bool on = [] {
        // (EglantinePS5) Off unless EDEN_ASSET_STORE=1: a store on the console's storage that never
        // starts over and grows to 4 GiB is not a fix for memory (the user's rule: no swap that
        // grows as the game goes on).
        const char* value = std::getenv("EDEN_ASSET_STORE");
        return value != nullptr && value[0] == '1';
    }();
    return on;
}
bool IsAssetId(std::uint32_t id) noexcept { return id >= AssetBase; }
int StoreFdOf(std::uint32_t id) noexcept { return IsAssetId(id) ? asset_store_fd : swap_store_fd; }
std::uint64_t StoreOffsetOf(std::uint32_t id) noexcept {
    return std::uint64_t{IsAssetId(id) ? id - AssetBase : id} * SwapUnit;
}
std::uint64_t StoreHashOf(std::uint32_t id) noexcept {
    return IsAssetId(id) ? asset_hashes[id - AssetBase] : swap_hashes[id];
}
// One past the last id of the store `id` is in.
std::uint32_t StoreEndOf(std::uint32_t id) noexcept { return IsAssetId(id) ? AssetBase + asset_count : swap_count; }
// May `count` more slots be appended to the store the slot being sent goes to (pack_mutex held)? An
// asset store without the room hands the slot to the swap store: a request for memory that would have
// had it there before has it still (AssetPass stops before the asset store is full).
// (EglantinePS5, EDEN_SWAP_REUSE) The first of `count` free slots of the swap store in a row, from where the last run
// ended and then from the store's start; SwapNoRun when there is none (pack_mutex held).
std::uint32_t SwapFreeRun(std::size_t count) noexcept {
    if (count == 0 || count > swap_count || swap_free_count.load(std::memory_order_relaxed) < count) return SwapNoRun;
    const std::uint32_t from = swap_free_cursor < swap_count ? swap_free_cursor : 0;
    for (int pass = 0; pass < 2; ++pass) {
        // (The second pass ends where a run that began before `from` could still end.)
        const std::uint32_t end =
            pass == 0 ? swap_count : static_cast<std::uint32_t>(std::min<std::size_t>(swap_count, from + count - 1));
        std::size_t run = 0;
        for (std::uint32_t slot = pass == 0 ? from : 0; slot < end; ++slot) {
            run = SwapSlotFree(slot) ? run + 1 : 0;
            if (run == count) return slot + 1 - static_cast<std::uint32_t>(count);
        }
    }
    return SwapNoRun;
}
bool StoreRoomFor(std::size_t count) noexcept {
    if (swap_append_asset) {
        if (asset_count + count <= asset_limit) return true;
        swap_append_asset = false;
    }
    if (swap_count + count <= swap_limit) return true;
    // (EglantinePS5) No room to append: over slots nothing refers to (SwapAppend), where there is a run of them.
    if (!SwapReuseOn()) return false;
    if (SwapFreeRun(count) != SwapNoRun) return true;
    if (swap_free_count.load(std::memory_order_relaxed) >= count) swap_no_run.fetch_add(1, std::memory_order_relaxed);
    return false;
}
// The GPU's caches hold pages of this slot now: what it holds is the game's copy of something the
// GPU has its own copy of.
bool GpuHolds(std::size_t slot) noexcept {
    auto* const table = gpu_cached_table.load(std::memory_order_acquire);
    return table != nullptr && slot < gpu_cached_slots && table[slot].load(std::memory_order_acquire) > 0;
}
// ---- (EglantinePS5) Storage the renderer reads (EDEN_SWAP_GPU_KEEP, default 1; 0: as before) ----
// The hook the GPU's caches had for this (eden_guest_gpu_cached, the core's device memory manager) never sees the NVN direct
// renderer, which reads a texture's storage straight from the guest's memory when it makes the texture's image and again when it
// makes it anew after letting it go (the budget, the pool's urgent eviction: 1,150 images in the seconds before run B2's
// 5 s frame at 298.7 s, which made 2,783). So that renderer stamps the slots of a texture's storage (eden_guest_gpu_source)
// when it reads them for an image's first content, when it lets go of an image made from them, and when its look-ahead
// queues them. A slot stamped within EDEN_SWAP_GPU_KEEP_S (300) is one the renderer will read again soon; written to the swap
// store, it comes back with the storage's reads on the replay thread. Such slots go to the store after the others:
//   1: a request after a failed allocation takes them in its last step (after the blocks kept idle, with the slots the game
//      rewrites); the keeper (EDEN_SWAP_KEEPER) takes them after every other candidate of its round; its sweep of slots in
//      units takes their idle units in a second round, if the first did not give enough;
//   2: as 1, and the keeper never writes them (a request still may).
// Packing in memory (zstd units, LZ4) and units the store holds already (nothing written) are as before for them.
struct GpuSourceTable {
    std::uintptr_t begin;
    std::size_t slots;
    std::atomic<std::uint32_t>* at; // per slot: ColdNow() at the last stamp, 0 never
};
std::atomic<GpuSourceTable*> gpu_source{nullptr};
std::atomic<std::uint64_t> gpu_source_calls{0}, gpu_passed_over{0}, gpu_taken{0};
unsigned GpuKeepMode() noexcept {
    static const unsigned mode = static_cast<unsigned>(std::min<std::size_t>(EnvOr("EDEN_SWAP_GPU_KEEP", 1), 2));
    return mode;
}
std::uint32_t ColdNow() noexcept;
[[maybe_unused]] bool GpuSourceRecent(std::size_t slot, std::uint32_t now) noexcept {
    if (GpuKeepMode() == 0) return false;
    const GpuSourceTable* const table = gpu_source.load(std::memory_order_acquire);
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    if (table == nullptr || range == nullptr || table->begin != range->begin.load(std::memory_order_relaxed) || slot >= table->slots)
        return false;
    static const std::uint32_t keep = static_cast<std::uint32_t>(EnvOr("EDEN_SWAP_GPU_KEEP_S", 300));
    const std::uint32_t at = table->at[slot].load(std::memory_order_relaxed);
    return at != 0 && at + keep > now; // (a stamp after `now` was read counts too)
}

// While a slot is being sent (pack_mutex held): to the asset store when it is one of those.
struct AssetSend {
    explicit AssetSend(std::size_t slot) noexcept { swap_append_asset = AssetStoreOn() && asset_store_fd >= 0 && GpuHolds(slot); }
    ~AssetSend() { swap_append_asset = false; }
};

std::uint64_t SwapNow() noexcept {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(now.tv_nsec);
}
bool SwapOn() noexcept { return swap_state.load(std::memory_order_acquire) == 1; }
// Why it is off, for the report (SwapOff may run in a fault handler: no stdio there).
std::atomic<const char*> swap_off_why{"not needed yet"};
std::atomic<int> swap_off_errno{0};
void SwapOff(const char* why) noexcept {
    const int error = errno;
    if (swap_state.exchange(2, std::memory_order_acq_rel) == 2) return;
    swap_off_errno.store(error, std::memory_order_relaxed);
    swap_off_why.store(why, std::memory_order_release);
    Note("EDEN_SWAP off\n");
}
extern "C" void eden_storage_wrote(const char* who, unsigned long long bytes, unsigned writes, unsigned long long ns) __attribute__((weak)); // (performance.cpp)
// Whole, or not at all.
// ---- (EglantinePS5, EDEN_SWAP_PARTS, default 0: one file, as before; 2 to 64) The swap store in several files ----
// an adventure game's pauses of 150-850 ms in play (run 430relA: a guest core's fault of 827.5 ms, in it one read of the store of 820.3 ms;
// run 438hold1: the replay thread 562.6 ms in the read of a texture's storage) were each one read of the store that waited for a write of
// the store the storage was slow with. In 34 runs no store read took over 100 ms in the 178 windows of 10 s without a slow store write, 23
// did in the 90 with one, and of 47,677 reads of OTHER files on the same storage in windows with writes of 500 ms and more none took over
// 11 ms: a read waits for the writes of its own file, not for the storage. So the store is cut into files of the same size each (store.bin
// stays empty), and a read waits only if its slot lies in the very file being written: with appends the last few MiB sent.
// What the store holds, its limit (EDEN_SWAP_MIB) and its index stay as they are; the parts start empty at each launch (and need
// EDEN_SWAP_WRITER, whose thread makes them). "hitch:   swap store reads" (vka_perf.c) says what the long reads waited for.
constexpr unsigned SwapPartsMost = 64;
int swap_part_fd[SwapPartsMost];         // (set before swap_parts, never changed after)
std::uint64_t swap_part_bytes = 0;       // each part's size; the last one takes whatever lies beyond
std::atomic<unsigned> swap_parts{0};
std::atomic<int> swap_writing_fd{-1};    // the file a write of the store is under way in
// io(file, bytes done so far, bytes of this piece, offset in that file) for each file the range lies in. In a fault handler too.
template <typename Io>
bool SwapEachPart(int fd, std::size_t size, std::uint64_t offset, Io&& io) noexcept {
    const unsigned parts = swap_parts.load(std::memory_order_acquire);
    if (parts == 0 || fd != swap_store_fd) return io(fd, std::size_t{0}, size, offset);
    for (std::size_t done = 0; done < size;) {
        const std::uint64_t at = offset + done, part = std::min<std::uint64_t>(at / swap_part_bytes, parts - 1), within = at - part * swap_part_bytes;
        const std::size_t piece = part == parts - 1 ? size - done
                                                    : static_cast<std::size_t>(std::min<std::uint64_t>(size - done, swap_part_bytes - within));
        if (!io(swap_part_fd[part], done, piece, within)) return false;
        done += piece;
    }
    return true;
}
bool SwapWriteFile(int fd, const void* from, std::size_t size, std::uint64_t offset) noexcept {
    const auto* bytes = static_cast<const char*>(from);
    std::size_t done = 0;
    unsigned writes = 0;
    timespec began{}, ended{};
    clock_gettime(CLOCK_MONOTONIC, &began);
    swap_writing_fd.store(fd, std::memory_order_release);
    while (done < size) {
        ++writes;
        const ssize_t wrote = pwrite(fd, bytes + done, size - done, static_cast<off_t>(offset + done));
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) break;
        done += static_cast<std::size_t>(wrote);
    }
    swap_writing_fd.store(-1, std::memory_order_release);
    clock_gettime(CLOCK_MONOTONIC, &ended);
    if (eden_storage_wrote)
        eden_storage_wrote("swap", done, writes, static_cast<unsigned long long>((ended.tv_sec - began.tv_sec) * 1'000'000'000ll + (ended.tv_nsec - began.tv_nsec)));
    return done == size;
}
bool SwapWriteAt(int fd, const void* from, std::size_t size, std::uint64_t offset) noexcept {
    return SwapEachPart(fd, size, offset, [from](int file, std::size_t done, std::size_t piece, std::uint64_t at) noexcept {
        return SwapWriteFile(file, static_cast<const char*>(from) + done, piece, at);
    });
}
// (EglantinePS5) Reads of 50 ms and more, by the write of the store seen when they began or ended: in the same file, in another, none.
std::atomic<std::uint64_t> swap_slow_reads[3];
// In a fault handler too.
bool SwapReadFile(int fd, void* to, std::size_t size, std::uint64_t offset) noexcept {
    auto* bytes = static_cast<char*>(to);
    std::size_t done = 0;
    while (done < size) {
        const ssize_t got = pread(fd, bytes + done, size - done, static_cast<off_t>(offset + done));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        done += static_cast<std::size_t>(got);
    }
    return done == size;
}
bool SwapReadAt(int fd, void* to, std::size_t size, std::uint64_t offset) noexcept {
    return SwapEachPart(fd, size, offset, [to](int file, std::size_t done, std::size_t piece, std::uint64_t at) noexcept {
        const int before = swap_writing_fd.load(std::memory_order_acquire);
        const std::uint64_t start = SwapNow();
        const bool ok = SwapReadFile(file, static_cast<char*>(to) + done, piece, at);
        if (SwapNow() - start >= 50'000'000ull) {
            const int after = swap_writing_fd.load(std::memory_order_acquire);
            swap_slow_reads[before == file || after == file ? 0 : before >= 0 || after >= 0 ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
        }
        return ok;
    });
}

// ---- (EglantinePS5) Swap-ins: who waited for the store, and what for (EDEN_SWAP_IN line every 10 s, the keeper's thread) ----
// an adventure game on a standard PS5 (run B2, build 310) had frames of 5.0 and 14.0 s whose new-texture path spent 4.7 and
// 13.8 s in memory-service faults, in a run whose swap store writes took 319 ms each (127 s for 399; the good runs 91 and 92:
// 34 and 10 ms each), while the report said reads=0: a slot in units reads its units back through UnitFill, which counted
// nothing. Here each read of the store made for a slot of the guest's memory is counted (preads, MiB, ms), and each fault that
// read the store or waited for another thread's work on its slot is counted by the thread that waited (the renderer's vk-*
// threads and "GPU", the guest's cores CPUCore_*, other) and by what the slot's holder was doing (sending it to the store, or
// reading it back from there: slot_io below).
enum : unsigned { WaitRenderer = 0, WaitGuest = 1, WaitOther = 2, WaitClasses = 3 };
struct SwapInCounts {
    // faults whose handler read the store, their ns in the handler, the units they read
    std::atomic<std::uint64_t> faults[WaitClasses], fault_ns[WaitClasses], units[WaitClasses];
    // faults that waited for another thread's work on their slot, the ns waited, and of them those behind a send to the
    // store (lookups and writes) and behind a read back from it
    std::atomic<std::uint64_t> waits[WaitClasses], wait_ns[WaitClasses], behind_write[WaitClasses], behind_read[WaitClasses];
};
SwapInCounts swap_in;
std::atomic<std::uint64_t> swap_in_preads{0}, swap_in_bytes{0}, swap_in_read_ns{0}, swap_in_read_max_ns{0}; // (max: since the last line)
std::atomic<std::uint64_t> swap_write_max_ns{0};                                                          // the longest append since the last line
std::atomic<int> swap_reads_busy{0};                // reads of the store under way now
std::atomic<std::uint64_t> swap_read_last_ns{0};    // (SwapNow) when the last one ended
thread_local std::uint64_t thread_swap_units = 0;   // 64 KiB units this thread read from the store (a fault's: the change across it)
// A read of the store for a slot of the guest's memory (a fault handler too: nothing allocated, nothing printed).
bool SwapInRead(int fd, void* to, std::size_t size, std::uint64_t offset) noexcept {
    swap_reads_busy.fetch_add(1, std::memory_order_acq_rel);
    const std::uint64_t start = SwapNow();
    const bool ok = SwapReadAt(fd, to, size, offset);
    const std::uint64_t end = SwapNow(), took = end - start;
    swap_reads_busy.fetch_sub(1, std::memory_order_acq_rel);
    swap_read_last_ns.store(end, std::memory_order_relaxed);
    swap_in_preads.fetch_add(1, std::memory_order_relaxed);
    swap_in_bytes.fetch_add(size, std::memory_order_relaxed);
    swap_in_read_ns.fetch_add(took, std::memory_order_relaxed);
    for (std::uint64_t most = swap_in_read_max_ns.load(std::memory_order_relaxed);
         took > most && !swap_in_read_max_ns.compare_exchange_weak(most, took, std::memory_order_relaxed);) {
    }
    thread_swap_units += size / (64 * 1024);
    return ok;
}
// (EglantinePS5, EDEN_SWAP_READS_FIRST, default 1; 0: as before) The store's reads before its writes. The keeper's writes
// (EDEN_SWAP_KEEPER: slots nothing touches, ahead of any failed allocation) are left for later while a read of the store is under
// way or ended less than EDEN_SWAP_READ_QUIET_MS (300) ago: a fault that reads its slot back then does not queue behind a write
// the storage takes hundreds of ms for (run B2). A write already under way goes in pieces of 256 KiB and lets a read that
// comes meanwhile go first (up to EDEN_SWAP_WRITE_YIELD_MS, 100, a write). Never longer than EDEN_SWAP_READ_DEFER_MAX_MS (2000)
// in a row: the keeper's work is what keeps a failed allocation from writing on the thread that waits for it. A request after
// a failed allocation (SwapWrites::Urgent) is never held back.
bool ReadsFirstOn() noexcept {
    static const bool on = EnvOr("EDEN_SWAP_READS_FIRST", 1) != 0;
    return on;
}
std::atomic<std::uint64_t> swap_deferred_for_reads{0}, swap_write_pauses{0}, swap_write_pause_ns{0};
std::uint64_t swap_defer_since_ns = 0;   // (pack_mutex) when the keeper's writes began to be left for reads; 0: they are not
bool swap_append_background = false;     // (pack_mutex) the write being made is the keeper's (SwapWrites::Budget)
// May a background write go now (pack_mutex held)? Counts the ones left for later.
bool BackgroundWriteMayGo() noexcept {
    if (!ReadsFirstOn()) return true;
    static const std::uint64_t quiet = EnvOr("EDEN_SWAP_READ_QUIET_MS", 300) * 1'000'000ull;
    static const std::uint64_t most = EnvOr("EDEN_SWAP_READ_DEFER_MAX_MS", 2000) * 1'000'000ull;
    const std::uint64_t now = SwapNow(), last = swap_read_last_ns.load(std::memory_order_relaxed);
    const bool reading = swap_reads_busy.load(std::memory_order_acquire) > 0 || (last != 0 && last + quiet > now);
    if (!reading) {
        swap_defer_since_ns = 0;
        return true;
    }
    if (swap_defer_since_ns == 0) swap_defer_since_ns = now;
    if (now - swap_defer_since_ns >= most) {
        swap_defer_since_ns = now; // (one goes, then they wait again)
        return true;
    }
    swap_deferred_for_reads.fetch_add(1, std::memory_order_relaxed);
    return false;
}
// (EglantinePS5, EDEN_SWAP_SLOW_MS, default 0: off, as before; headless/main.cpp sets 100 for an adventure game) The storage takes writes
// at its own pace. In run 377 (an adventure game, build 377) 992 writes of the store, 1,405 MiB in 29 minutes, took 858 s, most of them a
// multiple of 0.96 s, until the writes had paused for a minute or so; then some tens of MiB went at 10-150 ms each again. All that
// came meanwhile waited: a guest core reading a slot back (up to 958 ms: frames of 0.8-0.97 s with the renderer idle), and a
// request after a failed allocation, which waited for the write until its time was up (1.64-1.87 s, five times, for 22-36 MiB). So a
// piece of a write that takes longer than this many ms is a sign of a storage behind with its writes:
//  - the keeper's writes rest for EDEN_SWAP_SLOW_REST_MS (2000) after it, between the pieces of a slot too;
//  - a request with a time limit (RecoverMemory) neither begins a write nor waits for one meanwhile: it takes what needs no write.
//    A request without a limit waits as before, and ends the rest.
std::atomic<std::uint64_t> swap_piece_began_ns{0}, swap_rest_until_ns{0}, swap_slow_pieces{0}, swap_rest_ns{0};
std::atomic<bool> swap_writer_up{false}; // the store's writes have a thread of their own (SwapWriterStart)
std::atomic<bool> swap_hurry{false}; // a sender without a time limit waits for the write under way
bool SwapStorageSlow() noexcept {
    const std::uint64_t slow = EnvOr("EDEN_SWAP_SLOW_MS", 0) * 1'000'000ull;
    if (slow == 0) return false;
    const std::uint64_t began = swap_piece_began_ns.load(std::memory_order_acquire), now = SwapNow();
    return (began != 0 && now > began + slow) || now < swap_rest_until_ns.load(std::memory_order_acquire);
}
// One piece of a write, timed.
bool SwapWritePiece(int fd, const void* from, std::size_t size, std::uint64_t offset, std::uint64_t slow) noexcept {
    if (slow == 0) return SwapWriteAt(fd, from, size, offset);
    const std::uint64_t start = SwapNow();
    swap_piece_began_ns.store(start, std::memory_order_release);
    const bool ok = SwapWriteAt(fd, from, size, offset);
    const std::uint64_t end = SwapNow();
    if (end - start > slow) {
        swap_slow_pieces.fetch_add(1, std::memory_order_relaxed);
        swap_rest_until_ns.store(end + EnvOr("EDEN_SWAP_SLOW_REST_MS", 2000) * 1'000'000ull, std::memory_order_release);
    }
    swap_piece_began_ns.store(0, std::memory_order_release);
    return ok;
}
// The store's bytes of an append: whole, or not at all; a background write in pieces, letting reads go first.
bool SwapWriteStore(int fd, const void* from, std::size_t size, std::uint64_t offset, bool background) noexcept {
    const std::uint64_t slow = EnvOr("EDEN_SWAP_SLOW_MS", 0) * 1'000'000ull;
    if ((!background || !ReadsFirstOn()) && slow == 0) return SwapWriteAt(fd, from, size, offset);
    static const std::uint64_t yield_most = EnvOr("EDEN_SWAP_WRITE_YIELD_MS", 100) * 1'000'000ull;
    constexpr std::size_t Piece = 256 * 1024;
    std::uint64_t paused = 0;
    for (std::size_t done = 0; done < size; done += Piece) {
        const std::uint64_t rest_from = SwapNow();
        while (slow != 0 && background && swap_writer_up.load(std::memory_order_acquire) && !swap_hurry.load(std::memory_order_acquire) &&
               SwapNow() < swap_rest_until_ns.load(std::memory_order_acquire)) { // (the storage is behind: EDEN_SWAP_SLOW_MS)
            const timespec rest{0, 5'000'000};
            nanosleep(&rest, nullptr);
        }
        if (slow != 0) swap_rest_ns.fetch_add(SwapNow() - rest_from, std::memory_order_relaxed);
        if (background && ReadsFirstOn() && done != 0 && paused < yield_most && swap_reads_busy.load(std::memory_order_acquire) > 0) {
            const std::uint64_t t0 = SwapNow();
            swap_write_pauses.fetch_add(1, std::memory_order_relaxed);
            while (swap_reads_busy.load(std::memory_order_acquire) > 0 && paused + (SwapNow() - t0) < yield_most) {
                const timespec pause{0, 1'000'000};
                nanosleep(&pause, nullptr);
            }
            const std::uint64_t took = SwapNow() - t0;
            paused += took;
            swap_write_pause_ns.fetch_add(took, std::memory_order_relaxed);
        }
        if (!SwapWritePiece(fd, static_cast<const char*>(from) + done, std::min(Piece, size - done), offset + done, slow)) return false;
    }
    return true;
}
// ---- (EglantinePS5) The store's writes on a thread of their own (EDEN_SWAP_WRITER, default 1; 0: the thread that sends a slot writes) ----
// an adventure game's freeze (run 373, build 373): an area load took the pool's last 2.5 GiB within a second, and the replay thread,
// in eden_memory_recover, wrote idle slots to the store itself while the storage took 0.75 s a write (35 MiB in 26.9 s, a pipeline
// cache save of 93 MB beside it 89 s): 17.2 s for the first request, 9.4 s for the third, pack_mutex held all the while, and
// the frame needed many more. A write cannot be called back once begun, so whoever sends a slot only waits for it as long as it
// may: a request after a failed allocation until its time is up (RecoverMemory), the keeper until a request wants pack_mutex or
// EDEN_SWAP_WRITE_WAIT_MS (1000) have passed. A write left under way keeps swap_gather and its slots of the store; its slot of the
// guest's memory stays in memory, nothing refers to what is being written, and no other write begins. Once it is done
// (SwapJobSettle, by the next holder of pack_mutex that sends a slot) the store's table names its units: they are found by their
// contents, and the slot goes without a write. So nothing written is lost, and the storage's pace is the store's, not the game's.
constexpr std::uint32_t SwapLater = 0xFFFFFFFFu; // (SwapAppend) the write goes on, the caller does not wait for it
enum : unsigned { SwapJobIdle = 0, SwapJobPosted = 1, SwapJobDone = 2 };
struct SwapJob {
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
    std::atomic<unsigned> state{SwapJobIdle};
    std::atomic<std::uint64_t> began_ns{0};
    // (written by the sender before Posted, read by the writer until Done; ok the other way round)
    int store_fd = -1, index_fd = -1;
    const std::uint8_t* bytes = nullptr;
    std::uint64_t hashes[SwapUnits]{};
    std::size_t count = 0;
    std::uint64_t at = 0;
    bool background = false, ok = false;
    // (pack_mutex) a write its sender did not wait for, not settled yet; the id of its first slot of the store
    bool left = false;
    std::uint32_t first = 0;
};
SwapJob swap_job;
std::atomic<std::uint64_t> swap_jobs_left{0}, swap_jobs_settled{0};
extern std::atomic<int> pack_waiters;
