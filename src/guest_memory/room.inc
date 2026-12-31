// SPDX-License-Identifier: GPL-3.0-or-later
// room.inc, a part of guest_memory_service.inc: included once, there, at its place in the order.
// A measurement, off by default (EDEN_MEM_ROOM=1): what the guest's memory holds and what of it could go without the swap store.
// Owns: the notes of files read (eden_mem_room_read) and of images (RoomNoteImage).
// Lock: none of the service's; it only reads.
// Called by: the scanner's thread (MemRoomReport); the file service (eden_mem_room_read).

// ---- What could go without the swap store (EglantinePS5, measurement; EDEN_MEM_ROOM, default 0: nothing runs) ----
// With EDEN_MEM_ROOM=1, every EDEN_MEM_ROOM_S (60) seconds the scanner's thread logs what the guest's memory holds, in
// 64 KiB units, by the state of their slot, along two lines:
//   - storage of a texture: the NVN direct renderer names the storage of its live images (nvn_direct_mem_room, vka_tex.c)
//     and what each image is to it (RoomImage). Only a unit of which every 4 KiB page is a texture's counts for a class;
//     one that is a texture's in part is `part` (its other pages hold something else, so it could not go).
//   - bytes of the game's file: after each read of the game's files (the fs service, fs_read_note.h) a hash of each whole
//     4 KiB page it filled is kept (eden_mem_room_read). A unit of an Idle slot is `file` when all of its pages still hash
//     to what was read: it could be read from the game's own file again. Only what the game reads straight to where it
//     stays shows here (what it unpacks elsewhere does not). An Idle slot is read once for each time it was made Idle:
//     readable, not writable, under its lock, as PackSlot reads it; it stays Idle.
// EDEN_MEM_ROOM lines are MiB. Tables: 5 bytes for each 4 KiB of the guest's memory (~12 MiB), only when on.
// EDEN_MEM_ROOM_PINNED: the slots the GPU's views pin (RoomPinnedReport).
enum RoomImage : std::uint8_t { // (vka_tex.c names them by these numbers)
    RoomBc = 1,      // the image is the storage's own BC content, whole
    RoomAstc = 2,    // whole, but transcoded (ASTC to BC): the storage's bytes cannot be made from it
    RoomPlain = 4,   // whole, uncompressed
    RoomGpu = 8,     // the GPU wrote the image: its content is not the storage's
    RoomSmall = 16,  // the image lacks levels, or its content is not there yet: the storage is still to be read
    RoomChanged = 32, // the storage was written after the image was filled: it is to be read again
    RoomShown = 64   // (not the renderer's: RoomNoteViews) a view of the NVN direct renderer shows it: the GPU can reach it
};
using RoomNote = void (*)(void*, const void* host, std::size_t bytes, int image);
extern "C" int nvn_direct_mem_room(RoomNote note, void* context) __attribute__((weak));
namespace {
constexpr std::size_t RoomPage = 4096, RoomUnitPages = SwapUnit / RoomPage;
struct RoomTable {
    std::uintptr_t begin;
    std::size_t pages;
    std::uint32_t* file; // per page: a hash of what a read of the game's files left there, 0 none
    std::uint8_t* image; // per page: RoomImage bits, made anew for each report (the scanner's thread only)
};
std::atomic<RoomTable*> room_table{nullptr};
std::atomic<std::uint64_t> room_read_bytes{0};
bool MemRoomOn() noexcept {
    static const bool on = EnvOr("EDEN_MEM_ROOM", 0) != 0;
    return on;
}
RoomTable* RoomOf(SparseRange& range) noexcept {
    const std::uintptr_t begin = range.begin.load(std::memory_order_relaxed);
    const std::size_t pages = (range.end - begin) / RoomPage;
    RoomTable* table = room_table.load(std::memory_order_acquire);
    if (table != nullptr && table->begin == begin && table->pages == pages) return table;
    auto* const made = new (std::nothrow) RoomTable{begin, pages, static_cast<std::uint32_t*>(std::calloc(pages, sizeof(std::uint32_t))),
                                                    static_cast<std::uint8_t*>(std::calloc(pages, 1))};
    if (made != nullptr && made->file != nullptr && made->image != nullptr) {
        // (The one before, of another game's memory, stays: a reader may hold it.)
        if (room_table.compare_exchange_strong(table, made, std::memory_order_acq_rel)) return made;
    } else {
        table = nullptr;
    }
    if (made != nullptr) {
        std::free(made->file);
        std::free(made->image);
        delete made;
    }
    return table != nullptr && table->begin == begin && table->pages == pages ? table : nullptr;
}
std::uint32_t RoomHash(std::uintptr_t page) noexcept {
    return static_cast<std::uint32_t>(FullHash(page, RoomPage) >> 32) | 1u;
}
void RoomNoteImage(void* context, const void* host, std::size_t bytes, int image) {
    auto& table = *static_cast<RoomTable*>(context);
    const auto at = reinterpret_cast<std::uintptr_t>(host);
    if (at < table.begin || at >= table.begin + table.pages * RoomPage) return;
    const std::size_t first = (at - table.begin + RoomPage - 1) / RoomPage;
    const std::size_t end = std::min((at - table.begin + bytes) / RoomPage, table.pages);
    for (std::size_t page = first; page < end; ++page) table.image[page] |= static_cast<std::uint8_t>(image);
}
// The units of an Idle slot whose pages all still hold what was read from the game's files. False: not Idle any more.
bool RoomLookAtFile(SparseRange& range, const RoomTable& table, std::size_t slot, std::uint32_t* same) noexcept {
    const std::uint32_t* const file = table.file + slot * (SparseSlot / RoomPage);
    std::uint32_t noted = 0;
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        bool all = true;
        for (std::size_t page = 0; page < RoomUnitPages && all; ++page)
            all = __atomic_load_n(&file[unit * RoomUnitPages + page], __ATOMIC_RELAXED) != 0;
        if (all) noted |= 1u << unit;
    }
    *same = 0;
    if (noted == 0) return true;
    if (!TryLockSlot(range, slot)) return false;
    if (SlotState(range, slot) != SlotIdle) {
        UnlockSlot(range, slot, SlotState(range, slot));
        return false;
    }
    const std::uintptr_t at = SlotAddress(range, slot);
    if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_READ) != 0) std::abort();
    for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
        if (!(noted >> unit & 1)) continue;
        bool all = true;
        for (std::size_t page = unit * RoomUnitPages; page < (unit + 1) * RoomUnitPages && all; ++page)
            all = RoomHash(at + page * RoomPage) == __atomic_load_n(&file[page], __ATOMIC_RELAXED);
        if (all) *same |= 1u << unit;
    }
    if (mprotect(reinterpret_cast<void*>(at), SparseSlot, PROT_NONE) != 0) std::abort();
    UnlockSlot(range, slot, SlotIdle);
    return true;
}
void RoomNoteViews(RoomTable& table); // (with the views, below)
// The pinned slots, for the question whether pinning only what the GPU sees would give anything back: how much of them a view
// shows (16 KiB pages), and of the 64 KiB units no view shows a page of, how much is zero, how much is as it was at the report before (an
// estimate of what is idle: reads are not seen), and what LZ4 makes of 128 of the latter, others each time.
void RoomPinnedReport(SparseRange& range, const RoomTable& table) noexcept {
#ifdef PS5_NATIVE
    static std::vector<std::uint32_t> before; // (per unit: its hash at the last report, 0 none)
    static std::vector<char> packed;
    static std::size_t turn = 0;
    const std::uint64_t start_ns = SwapNow();
    const std::size_t slots = table.pages / (SparseSlot / RoomPage), units = slots * SwapUnits;
    if (before.size() != units) before.assign(units, 0);
    if (packed.empty()) packed.resize(SwapUnit + 1024);
    std::size_t pinned = 0, shown = 0, unseen = 0, zero = 0, still = 0, texture = 0, sampled = 0, to = 0, seen_still = 0;
    const std::size_t from = turn;
    for (std::size_t slot = 0; slot < slots; ++slot) {
        const bool here = SlotState(range, slot) == SlotOwn && SlotPinned(slot);
        pinned += here;
        for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
            std::uint32_t& last = before[slot * SwapUnits + unit];
            if (!here) {
                last = 0;
                continue;
            }
            const std::uint8_t* const image = table.image + (slot * SwapUnits + unit) * RoomUnitPages;
            std::size_t views = 0, textures = 0;
            for (std::size_t page = 0; page < RoomUnitPages; ++page) {
                views += (image[page] & RoomShown) != 0;
                textures += (image[page] & ~RoomShown) != 0;
            }
            shown += views;
            if (views != 0) {
                last = 0;
                continue;
            }
            ++unseen;
            texture += textures == RoomUnitPages;
            const std::uintptr_t at = SlotAddress(range, slot) + unit * SwapUnit;
            const auto* const word = reinterpret_cast<const std::uint64_t*>(at);
            bool zeroes = true;
            for (std::size_t i = 0; i < SwapUnit / 8 && zeroes; ++i) zeroes = word[i] == 0;
            if (zeroes) {
                ++zero;
                last = 0;
                continue;
            }
            const std::uint32_t hash = static_cast<std::uint32_t>(FullHash(at, SwapUnit) >> 32) | 1u;
            const bool same = last == hash;
            last = hash;
            if (!same) continue;
            ++still;
            if (++seen_still <= from || sampled >= 128 || &LZ4_compress_default == nullptr) continue;
            const int size = LZ4_compress_default(reinterpret_cast<const char*>(at), packed.data(), static_cast<int>(SwapUnit), static_cast<int>(packed.size()));
            ++sampled;
            to += size > 0 ? std::min<std::size_t>(static_cast<std::size_t>(size), SwapUnit) : SwapUnit;
        }
    }
    turn = sampled < 128 ? 0 : from + 128;
    const auto mib = [](std::size_t count) { return count * SwapUnit >> 20; };
    char line[360];
    const int length = std::snprintf(line, sizeof(line),
        "EDEN_MEM_ROOM_PINNED slots=%zuMiB shown=%zuMiB in_64k_units_not_shown=%zuMiB of_them zero=%zuMiB unwritten_since_last=%zuMiB "
        "textures=%zuMiB | LZ4 of %zu unwritten units: %zu%% | look_ms=%llu\n", pinned * (SparseSlot >> 20), shown * RoomPage >> 20, mib(unseen),
        mib(zero), mib(still), mib(texture), sampled, sampled != 0 ? to * 100 / (sampled * SwapUnit) : 0,
        (unsigned long long)((SwapNow() - start_ns) / 1'000'000));
    if (length > 0) Report(line);
#else
    (void)range, (void)table;
#endif
}
void MemRoomReport(SparseRange& range) noexcept {
    static std::uint64_t last_ns = 0;
    static const std::uint64_t every_ns = std::max<std::size_t>(EnvOr("EDEN_MEM_ROOM_S", 60), 30) * 1'000'000'000ull;
    const std::uint64_t start_ns = SwapNow();
    if (last_ns != 0 && start_ns - last_ns < every_ns) return;
    last_ns = start_ns;
    RoomTable* const table = RoomOf(range);
    if (table == nullptr || &nvn_direct_mem_room == nullptr) return;
    std::memset(table->image, 0, table->pages);
    const int images = nvn_direct_mem_room(RoomNoteImage, table);
    RoomNoteViews(*table);
    const std::uint64_t named_ns = SwapNow();
    const std::size_t slots = table->pages / (SparseSlot / RoomPage);
    // What each Idle slot was found to be, for the time it was made Idle at.
    struct Looked { std::uint32_t since = 0, same = 0; };
    static std::vector<Looked> looked;
    static std::uintptr_t looked_begin = 0;
    if (looked.size() != slots || looked_begin != table->begin) looked.assign(slots, Looked{}), looked_begin = table->begin;
    enum { None, Part, Bc, Astc, Plain, Gpu, Small, Changed, Classes };
    enum { Idle, Pinned, Own, Packed, States };
    std::size_t units[States][Classes] = {}, file[Classes] = {}, old2[Classes] = {}, old10[Classes] = {};
    std::size_t noted[States] = {}, held[States] = {}, missed = 0;
    const std::uint32_t now = ColdNow();
    for (std::size_t slot = 0; slot < slots; ++slot) {
        const std::uint8_t state = SlotState(range, slot);
        int row;
        if (state == SlotIdle) row = Idle;
        else if (state == SlotPacked) row = Packed;
        else if (state == SlotOwn || state == SlotClean) row = SlotPinned(slot) ? Pinned : Own;
        else continue;
        ++held[row];
        const std::uint32_t since = row == Idle && idle_since != nullptr ? idle_since[slot] : 0;
        std::uint32_t same = 0;
        if (row == Idle) {
            if (looked[slot].since != since + 1) {
                if (RoomLookAtFile(range, *table, slot, &same)) looked[slot] = {since + 1, same};
                else ++missed;
            }
            same = looked[slot].since == since + 1 ? looked[slot].same : 0;
        }
        for (std::size_t unit = 0; unit < SwapUnits; ++unit) {
            const std::size_t first = slot * (SparseSlot / RoomPage) + unit * RoomUnitPages;
            unsigned bits = 0, with = 0, read = 0;
            for (std::size_t page = first; page < first + RoomUnitPages; ++page) {
                const unsigned image = table->image[page] & ~unsigned{RoomShown};
                bits |= image;
                with += image != 0;
                read += __atomic_load_n(&table->file[page], __ATOMIC_RELAXED) != 0;
            }
            // (Several images over one unit: what stands most in the way of letting it go counts.)
            const int kind = with == 0                   ? None
                             : with < RoomUnitPages      ? Part
                             : (bits & RoomChanged) != 0 ? Changed
                             : (bits & RoomSmall) != 0   ? Small
                             : (bits & RoomGpu) != 0     ? Gpu
                             : (bits & RoomAstc) != 0    ? Astc
                             : (bits & RoomPlain) != 0   ? Plain
                                                         : Bc;
            ++units[row][kind];
            noted[row] += read == RoomUnitPages;
            if (row != Idle) continue;
            file[kind] += same >> unit & 1;
            old2[kind] += now - since >= 120;
            old10[kind] += now - since >= 600;
        }
    }
    const auto mib = [](std::size_t count) { return count * SwapUnit >> 20; };
    static const char* const names[States] = {"idle", "pinned", "own", "packed"};
    char line[1400];
    int n = std::snprintf(line, sizeof(line), "EDEN_MEM_ROOM images=%d name_ms=%llu look_ms=%llu missed=%zu file_read=%lluMiB |", images,
                          (unsigned long long)((named_ns - start_ns) / 1000000), (unsigned long long)((SwapNow() - named_ns) / 1000000), missed,
                          (unsigned long long)(room_read_bytes.load(std::memory_order_relaxed) >> 20));
    const auto row_out = [&](const char* name, const std::size_t* counts) {
        if (n > 0 && static_cast<std::size_t>(n) < sizeof(line))
            n += std::snprintf(line + n, sizeof(line) - static_cast<std::size_t>(n),
                               " %s: bc=%zu astc=%zu plain=%zu gpu=%zu small=%zu changed=%zu part=%zu none=%zu;", name, mib(counts[Bc]),
                               mib(counts[Astc]), mib(counts[Plain]), mib(counts[Gpu]), mib(counts[Small]), mib(counts[Changed]),
                               mib(counts[Part]), mib(counts[None]));
    };
    for (int row = 0; row < States; ++row) {
        char name[48];
        std::snprintf(name, sizeof(name), "%s %zu (read %zu)", names[row], held[row] * (SparseSlot >> 20), mib(noted[row]));
        row_out(name, units[row]);
    }
    row_out("idle still the file's", file);
    row_out("idle 2 min", old2);
    row_out("idle 10 min", old10);
    if (n > 0 && static_cast<std::size_t>(n) < sizeof(line) - 1) line[n] = '\n', line[n + 1] = 0;
    else line[sizeof(line) - 2] = '\n';
    Report(line);
    RoomPinnedReport(range, *table);
}
} // namespace
extern "C" int eden_mem_room_on(void) noexcept { return MemRoomOn() ? 1 : 0; }
// A read of the game's files just filled [host, host + bytes) of the guest's memory (its backing). Any thread.
extern "C" void eden_mem_room_read(const void* host, std::size_t bytes) noexcept {
    if (!MemRoomOn() || bytes == 0) return;
    SparseRange* const range = service_range.load(std::memory_order_acquire);
    const auto at = reinterpret_cast<std::uintptr_t>(host);
    if (range == nullptr || at < range->begin.load(std::memory_order_relaxed) || at + bytes > range->end) return;
    RoomTable* const table = RoomOf(*range);
    if (table == nullptr) return;
    const std::size_t from = at - table->begin, end = from + bytes;
    for (std::size_t page = from / RoomPage; page * RoomPage < end; ++page) {
        const bool whole = page * RoomPage >= from && (page + 1) * RoomPage <= end;
        __atomic_store_n(&table->file[page], whole ? RoomHash(table->begin + page * RoomPage) : 0u, __ATOMIC_RELAXED);
    }
    room_read_bytes.fetch_add(bytes, std::memory_order_relaxed);
}

// EglantinePS5 (measurement): the calling thread's faults on a slot of the guest's memory, cumulative:
