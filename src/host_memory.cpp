// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/host_memory.h"
#include "fastmem.h"
#include "piece_order.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#include <x86intrin.h>

#ifdef PS5_NATIVE
extern "C" {
std::int64_t sceKernelGetDirectMemorySize();
std::int32_t sceKernelAllocateDirectMemory(std::int64_t, std::int64_t, std::size_t, std::size_t, int, std::int64_t*);
std::int32_t sceKernelReleaseDirectMemory(std::int64_t, std::size_t);
std::int32_t sceKernelMapDirectMemory(void**, std::size_t, int, int, std::int64_t, std::size_t);
std::int32_t sceKernelReserveVirtualRange(void**, std::size_t, int, std::size_t);
std::int32_t sceKernelEnableDmemAliasing();
int sceKernelGetPageTableStats(int*, int*, int*, int*);
}
#endif

// (EglantinePS5) The 64-bit window's range, for the app's own memcpy, memmove and memset on it
// (src/window_memory.c). The app has it; absent in the host checks.
extern "C" void eden_window_memory_range(std::uintptr_t base, std::size_t size) __attribute__((weak));

// Self-test probe: a load that may fault, and the fallback a fault is sent to.
extern "C" {
std::uint64_t eden_fastmem_probe_load(const void* address, std::uint64_t* rsp);
void eden_fastmem_probe_load_fault();
void eden_fastmem_probe_load_resume();
void eden_fastmem_probe_fallback();
}
asm(R"(
    .text
    .p2align 4
    .globl eden_fastmem_probe_load, eden_fastmem_probe_load_fault, eden_fastmem_probe_load_resume
eden_fastmem_probe_load:
    movq %rsp, (%rsi)
eden_fastmem_probe_load_fault:
    movq (%rdi), %rax
eden_fastmem_probe_load_resume:
    ret
    .p2align 4
    .globl eden_fastmem_probe_fallback
eden_fastmem_probe_fallback:
    movabsq $0x5a17ed5a17ed5a17, %rax
    ret
)");

namespace Common {
void* AllocateMemoryPages(size_t size) noexcept;
void FreeMemoryPages(void* base, size_t size) noexcept;
// The guest's memory (memory_pages.cpp, guest_memory_service.inc): backed where the guest uses it, and given back
// when a slot holds only zeroes again. With a fastmem window the block must be one piece (AllocateGuestMemory).
void* AllocateGuestMemory(size_t size) noexcept;
void* AllocateGuestMemoryWhereUsed(size_t size) noexcept;
void ClearGuestMemory(std::uint8_t* at, std::uint64_t offset, std::size_t bytes, int fill) noexcept;
void FreeGuestMemory(void* base, size_t size) noexcept;
// The 64-bit window's aliases of the guest's slots (guest_memory_service.inc).
bool AliasGuestSlot(std::uintptr_t backing, std::uintptr_t window_at, bool writable, bool write, bool* promote,
                    std::size_t within = SIZE_MAX) noexcept;
bool AliasGuestPage(std::uintptr_t backing, std::uintptr_t at, std::uintptr_t region_at, bool writable, bool write,
                    bool* promote) noexcept;
bool AliasGuestPages(std::uintptr_t backing, std::uintptr_t at, std::uintptr_t region_at, std::size_t pieces, bool writable,
                     bool write, bool* promote) noexcept;
bool DropGuestAlias(std::uintptr_t backing, std::uintptr_t window_at) noexcept;
bool DropGuestAlias(std::uintptr_t backing, std::uintptr_t window_at, bool* voided) noexcept;
void VoidGuestWindowPieces(std::uintptr_t at, std::size_t bytes) noexcept;
bool GuestAliasShown(std::uintptr_t backing, std::uintptr_t window_at) noexcept;
void GuestPieceRun(std::uintptr_t backing, std::size_t* before, std::size_t* after) noexcept;
void GuestWindowCallReport(char* out, std::size_t size) noexcept;
// (EglantinePS5, measurement) Whether the slot at `backing` is Fine (read without its lock: for counters).
bool GuestSlotIsFine(std::uintptr_t backing) noexcept;
// (EglantinePS5) EDEN_FASTMEM64_FINE_PIECES: the pieces of Fine slots shown to reads (AliasGuestPages), and the count.
void GuestFinePiecesReport(char* out, std::size_t size) noexcept;
void GuestAliasCounts(std::uint64_t* made, std::uint64_t* dropped, std::uint64_t* refused) noexcept;
bool GuestSlotOwn(std::uintptr_t backing) noexcept;
// Pinned views of the guest's memory (guest_memory_service.inc).
struct GuestViewRun {
    std::size_t view_offset;
    std::uintptr_t backing;
    std::size_t bytes;
};
std::uint8_t* GuestViewMap(std::size_t length, const GuestViewRun* runs, std::size_t count) noexcept;
void GuestViewUnmap(std::uint8_t* view, std::size_t length) noexcept;
void GuestViewCounts(std::uint64_t* made, std::uint64_t* gone, std::uint64_t* failed, std::uint64_t* bytes, std::uint64_t* fill_bytes,
                     std::uint64_t* frees) noexcept;
// Alias regions (guest_memory_service.inc).
std::uint8_t* GuestAliasReserve(std::size_t length) noexcept;
bool GuestAliasMap(std::uint8_t* at, std::uintptr_t backing, std::size_t bytes) noexcept;
void GuestAliasUnmap(std::uint8_t* at, std::size_t bytes) noexcept;
void GuestAliasRelease(std::uint8_t* region) noexcept;
#ifdef PS5_NATIVE
std::int64_t DirectMemoryStart(const void* pointer) noexcept;
#endif
} // namespace Common

namespace {
constexpr std::size_t GuestPage = 0x1000;
constexpr std::size_t GuestPages = std::size_t{1} << 20; // the A32 address space
constexpr std::size_t Granule = 0x4000; // PS5 kernel page; host checks use the same groups
constexpr std::size_t PagesPerGranule = Granule / GuestPage;
constexpr std::size_t Chunks = GuestPages / PagesPerGranule;
constexpr std::size_t WindowBytes = GuestPages * GuestPage;
// One byte per guest page below the window: the JIT reads it at [r13 + page - MapBytes]
// (headless/checked-fastmem.cmake). A guard granule after the window stays reserved.
constexpr std::size_t MapBytes = GuestPages;
constexpr std::size_t ReserveBytes = MapBytes + WindowBytes + Granule;
constexpr std::uint8_t Readable = 1, Writable = 2; // Eden's requested page access
constexpr std::uint8_t ReadBlocked = 1, WriteBlocked = 2, Blocked = 3; // map byte bits
constexpr std::uint64_t ProbeMarker = 0x5a17ed5a17ed5a17ull;

std::atomic<bool> window_requested{false};
struct Counters {
    std::atomic<std::uint64_t> window, mapped_pages, aliased_chunks;
    std::atomic<std::uint64_t> map_calls, unmap_calls, protect_calls, kernel_calls, kernel_ns, failures;
} counters;
std::atomic<const std::uint8_t*> current_map{nullptr};

std::uint8_t Access(Common::MemoryPermission perms) {
    return (True(perms & Common::MemoryPermission::Read) ? Readable : 0) |
           (True(perms & Common::MemoryPermission::Write) ? Writable : 0);
}

[[noreturn]] void Fatal(const char* operation, std::size_t chunk, std::size_t count) {
    // A stale alias would expose freed memory to JIT code.
    std::printf("EDEN_FASTMEM_FATAL op=%s chunk=%zu count=%zu errno=%d\n", operation, chunk, count, errno);
    std::fflush(stdout);
    std::abort();
}

// Fault probe state; only the window self-test installs ProbeHandler.
struct Probe {
    std::uint64_t rsp;
    int signal;
    unsigned hits;
} probe;
void ProbeHandler(int signal, siginfo_t*, void* context) {
    auto& rip = Eden::Fastmem::ContextRip(context);
    if (rip != reinterpret_cast<std::uint64_t>(&eden_fastmem_probe_load_fault)) {
        std::signal(signal, SIG_DFL); // Not a probe: repeat the fault with the default action.
        return;
    }
    // The same fake call dynarmic's handler makes for a fastmem fault.
    auto& rsp = Eden::Fastmem::ContextRsp(context);
    probe.rsp = rsp;
    probe.signal = signal;
    ++probe.hits;
    rsp -= sizeof(std::uint64_t);
    *reinterpret_cast<std::uint64_t*>(rsp) = reinterpret_cast<std::uint64_t>(&eden_fastmem_probe_load_resume);
    rip = reinterpret_cast<std::uint64_t>(&eden_fastmem_probe_fallback);
}

// Guest pages [0, 4 GiB) aliased at 16 KiB granularity into one reserved window: a chunk
// is aliased (read-write) when its four guest pages map consecutive backing pages that
// start on a 16 KiB backing boundary; everything else stays reserved. Access control is
// the per-page map byte the JIT tests before each direct access, so protection changes
// (GPU tracking, guest permissions) are byte stores, never system calls or faults.
class Window {
public:
    std::uint8_t* base{}; // window start (fastmem arena); the map occupies the MiB below
#ifdef PS5_NATIVE
    using Backing = std::int64_t; // direct-memory start of the backing
#else
    using Backing = int; // shared file descriptor of the backing
#endif

    ~Window() {
        if (!reservation) return;
        current_map = nullptr;
        if (munmap(reservation, ReserveBytes) != 0) Fatal("release", 0, 0);
#ifdef PS5_NATIVE
        if (map_physical >= 0 && sceKernelReleaseDirectMemory(map_physical, MapBytes) != 0) Fatal("map-release", 0, 0);
#endif
        counters.window = 0;
        counters.mapped_pages = 0;
        counters.aliased_chunks = 0;
    }

    bool Create(std::uint8_t* backing_base, Backing backing_handle) {
        backing = backing_handle;
#ifdef PS5_NATIVE
        // RADV's PS5 winsys owns [0x2_0000_0000, 0x3_0000_0000) (its 32-bit window) and places
        // device memory with fixed mappings in [0x40_0000_0000, 0x80_0000_0000); a window there
        // lost its access map to the first GPU allocations. Stay between the two.
        void* address = reinterpret_cast<void*>(0x1000000000ull);
        const auto reserved = sceKernelReserveVirtualRange(&address, ReserveBytes, 0, Granule);
        const auto placed = reinterpret_cast<std::uintptr_t>(address);
        if (reserved != 0 || placed < 0x300000000ull || placed + ReserveBytes > 0x4000000000ull) {
            std::printf("EDEN_FASTMEM_WINDOW reserve=%08x address=%p\n", unsigned(reserved), address);
            if (reserved == 0) munmap(address, ReserveBytes);
            return false;
        }
        reservation = static_cast<std::uint8_t*>(address);
        (void)sceKernelEnableDmemAliasing(); // Reports zero regardless; the self-test checks.
        void* map_at = reservation;
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), MapBytes, Granule, 12, &map_physical) != 0 ||
            sceKernelMapDirectMemory(&map_at, MapBytes, PROT_READ | PROT_WRITE, MAP_FIXED, map_physical, Granule) != 0 ||
            map_at != reservation) {
            std::printf("EDEN_FASTMEM_WINDOW map=failed\n");
            return Abandon();
        }
#else
        void* address = mmap(nullptr, ReserveBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (address == MAP_FAILED) return false;
        reservation = static_cast<std::uint8_t*>(address);
        if (mmap(reservation, MapBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
            reservation)
            return Abandon();
#endif
        map = reservation;
        base = reservation + MapBytes;
        std::memset(map, Blocked, MapBytes);
        try {
            page_backing.assign(GuestPages, 0);
            page_access.assign(GuestPages, 0);
            chunk_aliased.assign(Chunks, 0);
            chunk_granule.assign(Chunks, 0);
        } catch (const std::bad_alloc&) {
            std::printf("EDEN_FASTMEM_WINDOW state=allocation\n");
            return Abandon();
        }
        if (const char* failure = SelfTest(backing_base)) {
            std::printf("EDEN_FASTMEM_CHECK ok=0 step=%s errno=%d\n", failure, errno);
            return Abandon();
        }
        counters.window = reinterpret_cast<std::uintptr_t>(base);
        current_map = map;
        return true;
    }

    void Map(std::size_t offset, std::size_t host_offset, std::size_t length, std::uint8_t access) {
        std::size_t first, last;
        if (!Pages(offset, length, first, last)) return;
        std::lock_guard lock{mutex};
        ++counters.map_calls;
        const std::size_t host = host_offset / GuestPage;
        for (std::size_t p = first; p <= last; ++p) {
            if (!page_backing[p]) ++counters.mapped_pages;
            page_backing[p] = static_cast<std::uint32_t>(host + (p - first) + 1);
            page_access[p] = access;
        }
        Update(first / PagesPerGranule, last / PagesPerGranule);
    }

    void Unmap(std::size_t offset, std::size_t length) {
        std::size_t first, last;
        if (!Pages(offset, length, first, last)) return;
        std::lock_guard lock{mutex};
        ++counters.unmap_calls;
        for (std::size_t p = first; p <= last; ++p) {
            if (page_backing[p]) --counters.mapped_pages;
            page_backing[p] = 0;
            page_access[p] = 0;
        }
        Update(first / PagesPerGranule, last / PagesPerGranule);
    }

    void Protect(std::size_t offset, std::size_t length, std::uint8_t access) {
        std::size_t first, last;
        if (!Pages(offset, length, first, last)) return;
        std::lock_guard lock{mutex};
        ++counters.protect_calls;
        std::fill(page_access.begin() + first, page_access.begin() + last + 1, access);
        Refresh(first, last);
    }

private:
    std::mutex mutex;
    std::uint8_t* reservation{};
    std::uint8_t* map{};
#ifdef PS5_NATIVE
    std::int64_t map_physical = -1;
#endif
    Backing backing{};
    std::vector<std::uint32_t> page_backing; // backing page + 1; 0 = unmapped
    std::vector<std::uint8_t> page_access;   // Readable | Writable as Eden requested
    std::vector<std::uint8_t> chunk_aliased;
    std::vector<std::uint32_t> chunk_granule; // backing granule of an aliased chunk

    bool Abandon() {
        munmap(reservation, ReserveBytes);
#ifdef PS5_NATIVE
        if (map_physical >= 0) sceKernelReleaseDirectMemory(map_physical, MapBytes);
        map_physical = -1;
#endif
        reservation = map = base = nullptr;
        return false;
    }

    // Inclusive guest page range of a request, clipped to the window.
    static bool Pages(std::size_t offset, std::size_t length, std::size_t& first, std::size_t& last) {
        if (offset >= WindowBytes || !length) return false;
        first = offset / GuestPage;
        last = (std::min(offset + length, WindowBytes) - 1) / GuestPage;
        return true;
    }

    bool Aliasable(std::size_t chunk, std::uint32_t& granule) const {
        const std::size_t page = chunk * PagesPerGranule;
        const std::uint32_t entry = page_backing[page];
        if (!entry || (entry - 1) % PagesPerGranule) return false;
        for (std::size_t i = 1; i < PagesPerGranule; ++i)
            if (page_backing[page + i] != entry + i) return false;
        granule = (entry - 1) / PagesPerGranule;
        return true;
    }

    // Blocked bits of a page on its own; pages past the window are blocked.
    std::uint8_t Own(std::size_t page) const {
        if (page >= GuestPages || !chunk_aliased[page / PagesPerGranule]) return Blocked;
        const auto access = page_access[page];
        return ((access & Readable) ? 0 : ReadBlocked) | ((access & Writable) ? 0 : WriteBlocked);
    }
    // A page's byte also carries its successor's blocks: direct accesses may cross into it.
    void Refresh(std::size_t first, std::size_t last) {
        for (std::size_t page = first ? first - 1 : 0; page <= last; ++page)
            map[page] = Own(page) | Own(page + 1);
    }
    void Block(std::size_t chunk, std::size_t count) {
        const std::size_t first = chunk * PagesPerGranule, last = (chunk + count) * PagesPerGranule - 1;
        for (std::size_t page = first ? first - 1 : 0; page <= last; ++page) map[page] = Blocked;
    }

    template<class Operation>
    bool Kernel(Operation&& operation) {
        const auto start = std::chrono::steady_clock::now();
        const bool ok = operation();
        counters.kernel_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count();
        ++counters.kernel_calls;
        return ok;
    }
    bool MapChunks(std::size_t chunk, std::size_t count, std::uint32_t granule) {
        auto* at = base + chunk * Granule;
        const std::size_t bytes = count * Granule;
        return Kernel([&] {
#ifdef PS5_NATIVE
            void* address = at;
            return sceKernelMapDirectMemory(&address, bytes, PROT_READ | PROT_WRITE, MAP_FIXED,
                                            backing + std::int64_t(granule) * std::int64_t(Granule),
                                            Granule) == 0 &&
                   address == at;
#else
            return mmap(at, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, backing,
                        off_t(granule) * off_t(Granule)) == at;
#endif
        });
    }
    bool UnmapChunks(std::size_t chunk, std::size_t count) {
        auto* at = base + chunk * Granule;
        const std::size_t bytes = count * Granule;
        return Kernel([&] {
#ifdef PS5_NATIVE
            // Reserved straight over the mapping (src/memory_pages.cpp, ReserveOver): unmapped first,
            // the range is free for a moment and another thread's mapping can land in it.
            void* address = at;
            if (sceKernelReserveVirtualRange(&address, bytes, MAP_FIXED, Granule) == 0 && address == at) return true;
            if (munmap(at, bytes) != 0) return false;
            address = at;
            return sceKernelReserveVirtualRange(&address, bytes, MAP_FIXED, Granule) == 0 && address == at;
#else
            return mmap(at, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
                        -1, 0) == at;
#endif
        });
    }

    void Update(std::size_t first, std::size_t last) {
        // 1. Withdraw aliases that no longer match their pages; block their bytes first.
        std::size_t run = 0, count = 0;
        const auto withdraw = [&] {
            if (!count) return;
            Block(run, count);
            if (!UnmapChunks(run, count)) Fatal("unmap", run, count);
            for (std::size_t c = run; c < run + count; ++c) chunk_aliased[c] = 0;
            counters.aliased_chunks -= count;
            count = 0;
        };
        for (std::size_t c = first; c <= last; ++c) {
            std::uint32_t granule = 0;
            if (chunk_aliased[c] && (!Aliasable(c, granule) || granule != chunk_granule[c])) {
                if (count++ == 0) run = c;
            } else {
                withdraw();
            }
        }
        withdraw();

        // 2. Alias chunks that became aliasable, in runs of consecutive backing granules.
        std::uint32_t run_granule = 0;
        const auto alias = [&] {
            if (!count) return;
            if (MapChunks(run, count, run_granule)) {
                for (std::size_t i = 0; i < count; ++i) {
                    chunk_aliased[run + i] = 1;
                    chunk_granule[run + i] = run_granule + static_cast<std::uint32_t>(i);
                }
                counters.aliased_chunks += count;
            } else {
                ++counters.failures; // Left reserved: accesses keep the page-table path.
            }
            count = 0;
        };
        for (std::size_t c = first; c <= last; ++c) {
            std::uint32_t granule = 0;
            const bool candidate = !chunk_aliased[c] && Aliasable(c, granule);
            if (candidate && count && granule == run_granule + count) {
                ++count;
                continue;
            }
            alias();
            if (candidate) {
                run = c;
                run_granule = granule;
                count = 1;
            }
        }
        alias();

        // 3. Publish access for every page of the updated chunks (and the page before).
        Refresh(first * PagesPerGranule, (last + 1) * PagesPerGranule - 1);
    }

    // Exercise the kernel operations the window relies on, with the fake call the JIT
    // fault handler makes, before any guest code runs. Returns the failing step.
    const char* SelfTest(std::uint8_t* backing_base) {
        struct sigaction action{}, previous_segv{}, previous_bus{};
        action.sa_sigaction = ProbeHandler;
        action.sa_flags = SA_SIGINFO;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGSEGV, &action, &previous_segv) != 0) return "install";
        if (sigaction(SIGBUS, &action, &previous_bus) != 0) {
            sigaction(SIGSEGV, &previous_segv, nullptr);
            return "install";
        }
        const char* failure = SelfTestSteps(backing_base);
        sigaction(SIGBUS, &previous_bus, nullptr);
        sigaction(SIGSEGV, &previous_segv, nullptr);
        return failure;
    }
    const char* SelfTestSteps(std::uint8_t* backing_base) {
        constexpr std::uint64_t pattern = 0x0123456789abcdefull;
        auto* word = reinterpret_cast<volatile std::uint64_t*>(backing_base + Granule + 8);
        std::uint64_t rsp = 0;
        if (map[MapBytes - 1] != Blocked) return "map";
        // Reserved memory faults; the fake call returns after the faulting load.
        probe = {};
        if (eden_fastmem_probe_load(base, &rsp) != ProbeMarker || probe.hits != 1) return "reserved-fault";
        if (probe.rsp != rsp) return "context-rsp";
        const int signal = probe.signal;
        // Two chunks alias the first two backing granules.
        if (!MapChunks(0, 2, 0)) return "alias";
        *word = pattern;
        if (eden_fastmem_probe_load(base + Granule + 8, &rsp) != pattern || probe.hits != 1) return "alias-read";
        // Unmapping one chunk re-reserves it and keeps its neighbour.
        if (!UnmapChunks(0, 1)) return "partial-unmap";
        if (eden_fastmem_probe_load(base + 8, &rsp) != ProbeMarker || probe.hits != 2) return "unmapped-fault";
        if (eden_fastmem_probe_load(base + Granule + 8, &rsp) != pattern || probe.hits != 2)
            return "neighbour-read";
        if (!UnmapChunks(1, 1)) return "unmap";
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 16; ++i) eden_fastmem_probe_load(base + Granule + 8, &rsp);
        const auto fault_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count() / 16;
        if (probe.hits != 18) return "final-fault";
        *word = 0;
        std::printf("EDEN_FASTMEM_CHECK ok=1 window=%p signal=%d fault_ns=%lld kernel_calls=%llu\n",
                    static_cast<void*>(base), signal, static_cast<long long>(fault_ns),
                    static_cast<unsigned long long>(counters.kernel_calls.load()));
        counters.kernel_calls = 0;
        counters.kernel_ns = 0;
        return nullptr;
    }
};
} // namespace

namespace {
// (EglantinePS5, measurement) EDEN_TLB_PROBE=1 (default 0: nothing runs): once, when the 64-bit window is made, whether
// the kernel gives direct memory mapped on 2 MiB boundaries large pages, and what a TLB miss costs here. 128 MiB of
// direct memory (2 MiB-aligned) is mapped three times: [a] at a 2 MiB-aligned address in one call with 2 MiB alignment
// (as a slot is shown whole: AliasGuestSlot, MapSlot); [b] 16 KiB off a 2 MiB boundary in one call (no large page can
// fit: the address and the memory are out of step); [c] 2 MiB-aligned but in calls of 512 KiB (as a region shown in
// runs of 32 pieces, EDEN_FASTMEM64_PIECE_RUN). A chain of dependent loads is walked through each view: "dram", one load
// in each 4 KiB page of the 128 MiB in random order (misses the caches and, with small pages, the TLBs); "cached", 4096
// loads 32 KiB apart (256 KiB of data that stays in the L2 cache, over 4096 pages: more than the L2 TLB's 2048 entries
// with 4 KiB pages, 64 entries with 2 MiB pages). [a] well below [b] in "cached": large pages are used; [a] ~= [b]: not
// (or misses cost nothing). [c] ~= [a]: adjacent mappings are joined into a large page; ~= [b]: pieces stay small. One
// line, EDEN_TLB_PROBE, on stderr (logs on). Takes ~0.1-0.3 s and the 128 MiB only while it runs.
#ifdef PS5_NATIVE
void TlbProbe() noexcept {
    const char* value = std::getenv("EDEN_TLB_PROBE");
    if (value == nullptr || value[0] != '1') return;
    constexpr std::size_t Large = 0x200000, Bytes = std::size_t{128} << 20, Span = Bytes + Large, Pages = Bytes / 4096;
    std::int64_t physical = -1;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), Bytes, Large, 12, &physical) != 0) {
        std::fprintf(stderr, "EDEN_TLB_PROBE skipped: no %zu MiB of direct memory\n", Bytes >> 20);
        return;
    }
    void* reserved = nullptr;
    if (sceKernelReserveVirtualRange(&reserved, 3 * Span, 0, Large) != 0) {
        (void)sceKernelReleaseDirectMemory(physical, Bytes);
        std::fprintf(stderr, "EDEN_TLB_PROBE skipped: no address space\n");
        return;
    }
    auto* const at = static_cast<std::uint8_t*>(reserved);
    std::uint8_t* const views[3] = {at, at + Span + 0x4000, at + 2 * Span};
    const auto map = [&](std::uint8_t* where, std::size_t bytes, std::int64_t from, std::size_t alignment) {
        void* address = where;
        return sceKernelMapDirectMemory(&address, bytes, PROT_READ | PROT_WRITE, MAP_FIXED, from, alignment) == 0 &&
               address == where;
    };
    bool ok = map(views[0], Bytes, physical, Large) && map(views[1], Bytes, physical, 0x4000);
    for (std::size_t run = 0, Run = 0x80000; ok && run < Bytes; run += Run)
        ok = map(views[2] + run, Run, physical + std::int64_t(run), 0x4000);
    std::vector<std::uint32_t> order;
    if (ok) {
        try {
            order.resize(Pages);
        } catch (...) {
            ok = false;
        }
    }
    double ns[2][3]{};
    if (ok) {
        std::uint64_t seed = 0x9e3779b97f4a7c15ull;
        const auto next = [&seed] {
            seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
            return seed;
        };
        const auto now = [] {
            timespec t{};
            clock_gettime(CLOCK_MONOTONIC, &t);
            return static_cast<std::uint64_t>(t.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(t.tv_nsec);
        };
        // A node's place: its page, at a cache line that moves from page to page (no set conflicts).
        const auto place = [](std::uint32_t page, std::size_t stride) {
            return std::uint64_t(page) * stride + (std::uint64_t(page) * 7 % 64) * 64;
        };
        for (int test = 0; test < 2; ++test) {
            const std::size_t nodes = test == 0 ? Pages : 4096, stride = test == 0 ? 4096 : Bytes / 4096;
            for (std::size_t i = 0; i < nodes; ++i) order[i] = static_cast<std::uint32_t>(i);
            for (std::size_t i = nodes - 1; i > 0; --i) std::swap(order[i], order[next() % (i + 1)]);
            for (std::size_t i = 0; i < nodes; ++i)  // one cycle through every node, written through [a]
                *reinterpret_cast<std::uint64_t*>(views[0] + place(order[i], stride)) = place(order[(i + 1) % nodes], stride);
            const std::size_t steps = test == 0 ? 2 * nodes : 64 * nodes;
            for (int view = 0; view < 3; ++view) {
                double best = 0;
                for (int round = 0; round < 3; ++round) {
                    std::uint64_t offset = place(order[0], stride);
                    for (std::size_t i = 0; i < nodes; ++i)  // warm: the caches and TLBs as they settle
                        offset = *reinterpret_cast<const volatile std::uint64_t*>(views[view] + offset);
                    const std::uint64_t start = now();
                    for (std::size_t i = 0; i < steps; ++i)
                        offset = *reinterpret_cast<const volatile std::uint64_t*>(views[view] + offset);
                    const double per = double(now() - start) / double(steps);
                    best = round == 0 ? per : std::min(best, per);
                    if (offset >= Bytes) std::abort();  // (the chain's last offset is used: the loop stays)
                }
                ns[test][view] = best;
            }
        }
    }
    if (munmap(reserved, 3 * Span) != 0) std::abort();
    if (sceKernelReleaseDirectMemory(physical, Bytes) != 0) std::abort();
    if (!ok) {
        std::fprintf(stderr, "EDEN_TLB_PROBE skipped: a mapping was refused\n");
        return;
    }
    const auto verdict = [](double large, double small) {
        return large < 0.7 * small ? "yes" : large < 0.9 * small ? "probably" : "no";
    };
    std::fprintf(stderr,
                 "EDEN_TLB_PROBE ns/load dram: aligned=%.1f off_2m=%.1f runs_512k=%.1f cached: aligned=%.1f off_2m=%.1f "
                 "runs_512k=%.1f large_pages_aligned=%s large_pages_runs=%s\n",
                 ns[0][0], ns[0][1], ns[0][2], ns[1][0], ns[1][1], ns[1][2], verdict(ns[1][0], ns[1][1]),
                 verdict(ns[1][2], ns[1][1]));
}
#endif

// ---- The 64-bit window (EDEN_FASTMEM64=1; backported from ProsperoEden, GPL-3.0-or-later) ----
// The page table's fastmem arena for 64-bit games, shown lazily. A JIT access faults on a 2 MiB
// region that shows nothing. If all 512 pages of that guest region map one 2 MiB-aligned stretch of
// the guest's memory with the same access, the slot there is shown as one large page
// (guest_memory_service.inc, AliasGuestSlot) and the access repeats. A region that cannot be shown
// whole shows the 16 KiB piece around the access when its four pages are mapped in line. Otherwise
// the JIT's fallback runs and dynarmic moves that access site onto the page-table path. 2^38 bytes
// cover every guest address a 64-bit title uses; the JIT range-checks to that (Window64Bits).
std::atomic<bool> window64_requested{false};
std::atomic<std::uint64_t> window64_base{0};
std::atomic<bool> window64_guarded{false};
struct Window64Counts {
    std::atomic<std::uint64_t> whole, pieces, read_only, promoted;
    std::atomic<std::uint64_t> no_region, partial, inconsistent, blocked, blocked_write, unaligned, slot_refused;
    std::atomic<std::uint64_t> piece_refused, piece_cap, small_regions;
    // (EglantinePS5) Faults that showed a run of pieces (EDEN_FASTMEM64_PIECE_RUN), and the pieces they showed besides
    // their own: the faults spared.
    std::atomic<std::uint64_t> piece_runs, run_pieces;
    // Why a piece was not shown: a page of it unmapped, read-blocked (or write-blocked for a write),
    // its pages not in line in the backing, the backing off 16 KiB, or the slot refused it.
    std::atomic<std::uint64_t> piece_unmapped, piece_blocked, piece_scattered, piece_misaligned, piece_slot;
    // Misaligned pieces by the guest's 4 GiB area (address >> 32), and how far off 16 KiB their
    // backing is (in 4 KiB pages: 1, 2 or 3): which memory keeps sites off the window.
    std::array<std::atomic<std::uint64_t>, 64> misaligned_area;
    std::array<std::atomic<std::uint64_t>, 4> misaligned_phase;
    std::atomic<std::uint64_t> drop_map, drop_unmap, drop_protect;
    // (EglantinePS5, measurement) Pieces shown, by why their region could not be shown whole:
    // [0] partly mapped, [1] its pages not one stretch of the backing, [2] read-blocked pages,
    // [3] a write beside write-blocked pages, [4] the backing off 2 MiB, [5] the slot refused.
    std::array<std::atomic<std::uint64_t>, 6> pieces_from;
    // (EglantinePS5, measurement) The refusals by what they mean for the site (fastmem.h, Window64Refusal).
    std::array<std::atomic<std::uint64_t>, Eden::Fastmem::RefusalKinds> refused_why;
    // (EglantinePS5) Regions shown whole although the guest maps them only in part (EDEN_FASTMEM64_WHOLE_PARTIAL),
    // and regions in pieces shown whole again when their last block went (EDEN_FASTMEM64_REGROW).
    std::atomic<std::uint64_t> whole_partial, regrown;
    // (EglantinePS5) Protect on regions in pieces (EDEN_FASTMEM64_PROTECT_RUN): the mprotect calls, the pieces they were
    // for, and the runs refused in one call and done piece by piece.
    std::atomic<std::uint64_t> protect_calls, protect_pieces, protect_split;
} window64_counts;
// The refusal's reason for the JIT's callback (this thread's), and its count.
inline void Window64Refused(Eden::Fastmem::Window64Refusal why) noexcept {
    Eden::Fastmem::window64_last_refusal = why;
}

constexpr std::size_t Window64Bytes = std::size_t{1} << Eden::Fastmem::Window64Bits;
struct Window64 {
    static constexpr std::size_t Region = 0x200000, RegionPages = Region / GuestPage;
    static constexpr std::size_t Piece = 0x4000, PiecePages = Piece / GuestPage, Pieces = Region / Piece;
    struct State {
        std::uintptr_t start = 0;          // the backing address the region's first page maps to
        bool consistent = true;            // every mapped page agrees with `start`
        // When not: each page's backing page (from backing_base) + 1, 0 = none.
        std::unique_ptr<std::uint32_t[]> backing_pages;
        std::vector<std::uintptr_t> piece_backings; // one backing address per 2 MiB slot that pieces show
        bool small = false;                // shows 16 KiB pieces (AliasGuestPage)
        std::uint32_t small_turn = 0;      // its entry in small_order
        std::bitset<Pieces> pieces;        // which pieces are shown
        // (EglantinePS5) What the window may show here since the region was last dropped (Drop): the pieces
        // ShowPiece mapped (kept through a promotion that voided them: a superset of what is mapped), and
        // whether the region was shown whole (AliasGuestSlot), which pieces may then lie over. DropPieces.
        std::bitset<Pieces> shown_pieces;
        bool shown_whole = false;
        std::array<std::uint32_t, Pieces> piece_slot{}; // the 2 MiB slot (backing >> 21, + 1) each piece was last shown from
        std::array<std::uint8_t, Pieces> piece_protection{}; // each shown piece's PROT_* bits
        std::bitset<RegionPages> mapped, read_blocked, write_blocked; // Eden's access, page by page
        std::uint8_t regrows = 0;          // (EglantinePS5) times Regrow showed it whole again (EDEN_FASTMEM64_REGROW)
    };
    std::uint8_t* base{};
    std::uintptr_t backing_base{};
    std::mutex mutex;
    const char* last_refusal = ""; // why ShowPiece last showed nothing (for FaultStrict's report)
    std::unordered_map<std::uint32_t, State> regions;

    // Each region shown in pieces costs one of the title's 16,384 CPU page tables, which the game,
    // the GPU driver and the window share: a new one is refused once fewer than PageTablesKept are
    // free (a fixed cap where the count is unavailable).
    static constexpr std::uint64_t SmallRegionCap = 768;
    static constexpr int PageTablesKept = 1024;
    static bool PageTablesLeft(std::uint64_t small_regions) {
#ifdef PS5_NATIVE
        int cpu_tables = 0, cpu_free = 0, gpu_tables = 0, gpu_free = 0;
        if (sceKernelGetPageTableStats(&cpu_tables, &cpu_free, &gpu_tables, &gpu_free) == 0)
            return cpu_free > PageTablesKept;
#endif
        return small_regions < SmallRegionCap;
    }
    std::uintptr_t RegionAt(std::uint32_t region) const {
        return reinterpret_cast<std::uintptr_t>(base) + std::uintptr_t(region) * Region;
    }
    // (EglantinePS5) EDEN_FASTMEM64_DROP_ONCE (default 1; 0 = once for each slot, as before): a region is shown
    // nothing again once a drop, however many slots its pieces came from (Common::DropGuestAlias).
    static bool DropOnce() {
        static const bool on = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_DROP_ONCE");
            return value == nullptr || value[0] != '0';
        }();
        return on;
    }
    // (EglantinePS5) EDEN_FASTMEM64_WHOLE_PARTIAL=<pages> (default 0: off, as before; 1-511): a region the guest maps only
    // in part, with at least that many of its 512 pages mapped, is shown whole (one 2 MiB mapping, which the kernel can
    // back with a large page) when its mapped pages lie in line in one 2 MiB-aligned slot of the backing and none of them
    // is read-blocked (writable when none is write-blocked). It was shown in 16 KiB pieces, a TLB entry (or four) each:
    // "pieces_from: partial" is the largest source of pieces (an adventure game, run F1: 81.5k of 150k).
    // Its unmapped pages then show the backing in line with the mapped ones instead of faulting, as the pieces' rule
    // already does inside a 16 KiB piece (EDEN_FASTMEM64_STRICT_PIECES): only an access the guest's own page table
    // refuses reaches them (a stray pointer: a crash on the original console, other memory of the slot here). A guest map or
    // unmap of a page in the region drops it whole (DropPieces: shown_whole), so a page mapped later is never shown
    // from a stale backing. Off by default until measured on the console (a game that maps and unmaps memory 16 KiB at
    // a time in a region shown whole pays a 2 MiB void and a refault each time).
    static std::size_t WholePartialPages() {
        static const std::size_t pages = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_WHOLE_PARTIAL");
            const long n = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
            return n <= 0 ? std::size_t{0} : static_cast<std::size_t>(std::min<long>(n, static_cast<long>(RegionPages)));
        }();
        return pages;
    }
    static bool WholePartial(const State& state) {
        const std::size_t pages = WholePartialPages();
        return pages != 0 && state.mapped.count() >= pages;
    }
    // (EglantinePS5) EDEN_FASTMEM64_REGROW=<times> (default 0: off, as before; at most 255): a region shown in 16 KiB pieces
    // because of a blocked page (GPU write tracking: a write beside a write-protected page, "pieces_from: blocked_write")
    // stayed in pieces for the session once every piece it uses was shown, as nothing faults there again: Protect only
    // ever narrows a piece. With this, a Protect that lifts the region's last block shows it whole again at once (one
    // 2 MiB mapping over the pieces, no fault), at most <times> times a region: a region whose pages are tracked and
    // untracked over and over stays in pieces after that (each regrow is undone by the next protect, a 2 MiB void).
    static unsigned RegrowCap() {
        static const unsigned cap = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_REGROW");
            const long n = value != nullptr ? std::strtol(value, nullptr, 10) : 0;
            return static_cast<unsigned>(std::clamp<long>(n, 0, 255));
        }();
        return cap;
    }
    // A region in pieces just shown whole from the slot at state.start (Fault, Regrow): the entries other slots kept
    // for it go without a call (the whole mapping replaced their pieces), so that a later change of those slots does
    // not void the region behind Window64's back while the slot's own entry still says it is shown (AliasGuestSlot
    // would then answer "shown" without mapping, and the access would fault again for ever). Window mutex held.
    void ForgetOtherSlots(std::uint32_t region, State& state) {
        for (const std::uintptr_t backing : state.piece_backings) {
            if ((backing >> 21) == (state.start >> 21)) continue;
            bool voided = true;  // (nothing of the slot is shown there any more: no void)
            (void)Common::DropGuestAlias(backing, RegionAt(region), &voided);
        }
    }
    // See RegrowCap. Window mutex held; the region is in pieces and every page of it now allows reads and writes.
    bool Regrow(std::uint32_t region, State& state) {
        const unsigned cap = RegrowCap();
        if (cap == 0 || !state.small || state.regrows >= cap) return false;
        const bool partial = !state.mapped.all();
        if ((partial && !WholePartial(state)) || !state.consistent || !state.start) return false;
        if ((state.read_blocked & state.mapped).any() || (state.write_blocked & state.mapped).any()) return false;
        if ((state.start - backing_base) % Region) return false;
        bool promote = false;  // (a slot without a block of its own is shown read-only, as a read fault would show it)
        if (!Common::AliasGuestSlot(state.start, RegionAt(region), true, false, &promote)) return false;
        ForgetOtherSlots(region, state);
        state.piece_backings.clear();
        state.small = false;
        state.pieces.reset();
        state.shown_whole = true;
        ++state.regrows;
        window64_counts.small_regions.fetch_sub(1, std::memory_order_relaxed);
        window64_counts.regrown.fetch_add(1, std::memory_order_relaxed);
        if (partial) window64_counts.whole_partial.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    std::atomic<std::uint64_t> drops_bare{0};   // drops of a region that showed nothing any more: no system call
    void Drop(std::uint32_t region, State& state, std::atomic<std::uint64_t>& why) {
        const auto window_at = RegionAt(region);
        // Every mapping in the window is made under `mutex` (held here) and leaves its slot an entry for the
        // region until the region is voided whole. A region in pieces that was never shown whole since its
        // last drop, whose pieces DropPieces has all voided, shows nothing: its entries go without a call.
        bool voided = DropOnce() && PieceDrop() && state.small && !state.shown_whole && state.shown_pieces.none();
        if (voided) drops_bare.fetch_add(1, std::memory_order_relaxed);
        bool* const once = DropOnce() ? &voided : nullptr;
        bool dropped = state.start && Common::DropGuestAlias(state.start, window_at, once);
        state.shown_pieces.reset();
        state.shown_whole = false;
        if (state.small) {
            // Pieces may come from other slots: a region off a 2 MiB boundary spans two.
            for (const std::uintptr_t backing : state.piece_backings)
                dropped |= Common::DropGuestAlias(backing, window_at, once);
            state.piece_backings.clear();
            state.small = false;
            state.pieces.reset();
            window64_counts.small_regions.fetch_sub(1, std::memory_order_relaxed);
        }
        if (dropped) why.fetch_add(1, std::memory_order_relaxed);
    }
    // A slot without a block of its own, written through the window: take one as a write to the
    // backing would (guest_memory_service.inc).
    static bool Promote(std::uintptr_t backing, bool write) {
        const auto take = Eden::Fastmem::guest_write_fault.load(std::memory_order_acquire);
        const std::uint64_t start = __rdtsc();
        const bool done = take && take(reinterpret_cast<void*>(backing), write ? 1 : 0);
        Eden::Fastmem::window64_times.promote_ticks.fetch_add(__rdtsc() - start, std::memory_order_relaxed);
        Eden::Fastmem::window64_times.promotes.fetch_add(1, std::memory_order_relaxed);
        if (!done) return false;
        window64_counts.promoted.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    static bool SwitchOn(const char* name) {
        const char* value = std::getenv(name);
        return value == nullptr || value[0] != '0';
    }
    // (EglantinePS5) EDEN_FASTMEM64_PROMOTE_OUT (default 1; 0 = as before): a slot that needs memory before the window can show it gets
    // that memory with the window's lock let go of, and the fault looks at everything again after it. A unit back from the packed store
    // takes ~60 us (zstd, a mapping; EDEN_UNITS back_avg_us), a read from the swap store far longer, and every other core's window
    // fault, whatever memory it was for, waited behind it (run 413c, second 408: 2,042 units back, 152 us a fault).
    static bool PromoteOut() {
        static const bool on = SwitchOn("EDEN_FASTMEM64_PROMOTE_OUT");
        return on;
    }
    // Where the memory is to come from, for Fault to ask once it has let go of the lock (set only while FaultOnce runs for it), and
    // whether a promotion was made under the lock for this fault. Window mutex held.
    std::uintptr_t* promote_later = nullptr;
    bool promoted_here = false;
    // (EglantinePS5) EDEN_FASTMEM64_SPIN_US=<us> (default 40; 0 = as before): how long a fault asks for the window's lock before it sleeps for
    // it. What is done under the lock is mostly one mapping call, 12 to 16 us; a sleep and a wake take longer, and the lock goes from
    // sleeper to sleeper while an area loads on several cores.
    static std::uint64_t SpinTicks() {
        static const std::uint64_t ticks = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_SPIN_US");
            const long us = value != nullptr ? std::strtol(value, nullptr, 10) : 40;
            return static_cast<std::uint64_t>(std::clamp<long>(us, 0, 1000)) * 1600;  // (the TSC's 1.6 GHz)
        }();
        return ticks;
    }
    void LockForFault() {
        if (mutex.try_lock()) return;
        const std::uint64_t start = __rdtsc(), most = SpinTicks();
        bool have = false;
        while (!have && __rdtsc() - start < most) {
            for (int i = 0; i < 16; ++i) _mm_pause();
            have = mutex.try_lock();
        }
        if (!have) mutex.lock();
        Eden::Fastmem::window64_times.wait_ticks.fetch_add(__rdtsc() - start, std::memory_order_relaxed);
        Eden::Fastmem::window64_times.waits.fetch_add(1, std::memory_order_relaxed);
    }
    // (EglantinePS5) EDEN_FASTMEM64_AGAIN_RUN (default 1; 0 = as before): pieces noted as shown join a fault's run where a fault of their own is
    // near certain. The memory service voids a 64 KiB unit of a slot in the window behind this record's back (EDEN_CRAM_PIN_PARTS), and its four
    // pieces took a fault each: a piece noted as shown that faults anyway brings its unit's others. And a write to a piece shown read-only
    // (write tracking that has ended since) makes the read-only pieces beside it writable with it, where all their pages allow it.
    static bool AgainRun() {
        static const bool on = SwitchOn("EDEN_FASTMEM64_AGAIN_RUN");
        return on;
    }
    // (EglantinePS5) EDEN_FASTMEM64_RESHOW (default 1; 0 = as before): a region a change of a slot voided behind this record's back is shown again
    // in runs, as at first. Its pieces stayed noted as shown, RunOfPieces takes none of those, and so each 16 KiB took a fault of its own from
    // then on (an adventure game's area load, run 393: of 83,744 faults in 10 s only 8,908 showed more than one piece). A
    // slot without an entry for the region shows nothing there (every mapping leaves one, and goes with it): its pieces are noted as
    // not shown. Another slot's stay noted, as they may be shown. Also, a run stops where the memory behind it does (a slot in units,
    // GuestPieceRun) in place of one piece alone, and the fault that had its slot promoted shows a run too.
    static bool Reshow() {
        static const bool on = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_RESHOW");
            return value == nullptr || value[0] != '0';
        }();
        return on;
    }
    static void ForgetVoided(State& state, std::uintptr_t backing, std::uintptr_t region_at) {
        if (!state.small || state.pieces.none() || Common::GuestAliasShown(backing, region_at)) return;
        const auto slot = static_cast<std::uint32_t>(backing >> 21) + 1;
        for (std::size_t p = 0; p < Pieces; ++p)
            if (state.pieces[p] && state.piece_slot[p] == slot) state.pieces.reset(p);
    }
    // The 16 KiB holding `address` on its own, when its four guest pages are mapped, in line in the
    // backing and readable (and writable, for a write; else it is shown read-only).
    // `leak`: shown read-write although pages beside the accessed one are write-blocked
    // (FaultStrict: host code wrote a page that shares its 16 KiB with tracked ones).
    bool ShowPiece(std::uint32_t region, State& state, std::uintptr_t address, bool write, bool leak = false) {
        const auto region_at = RegionAt(region);
        const std::size_t first = (address - region_at) / Piece * PiecePages;
        bool writable = true;
        auto& counts = window64_counts;
        // A piece may hold unmapped pages beside its mapped ones (a stack's guard page, a lone TLS
        // page): they show the backing that lines up with the piece, which only an access the
        // guest's own page table would refuse can reach. Refusing them kept ~450k accesses of an
        // racing game session off the window. The accessed page itself must be mapped.
        // EDEN_FASTMEM64_STRICT_PIECES=1 refuses such pieces (as ProsperoEden's switch of that name).
        static const bool strict = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_STRICT_PIECES");
            return value != nullptr && value[0] == '1';
        }();
        if (!state.mapped[(address - region_at) / GuestPage])
            return Window64Refused(Eden::Fastmem::RefusedUnmapped), last_refusal = "piece: unmapped", counts.piece_unmapped.fetch_add(1, std::memory_order_relaxed), false;
        for (std::size_t i = first; i < first + PiecePages; ++i) {
            if (!state.mapped[i]) {
                if (strict) return Window64Refused(Eden::Fastmem::RefusedUnmapped), last_refusal = "piece: unmapped", counts.piece_unmapped.fetch_add(1, std::memory_order_relaxed), false;
                continue;
            }
            if (state.read_blocked[i]) return Window64Refused(Eden::Fastmem::RefusedReadBlocked), last_refusal = "piece: blocked", counts.piece_blocked.fetch_add(1, std::memory_order_relaxed), false;
            if (!leak) writable &= !state.write_blocked[i];
        }
        if (write && !writable) {
            // (the written page itself is protected: its tracker must hear of the write; or only pages beside it)
            Window64Refused(state.write_blocked[(address - region_at) / GuestPage] ? Eden::Fastmem::RefusedWriteTracked
                                                                                   : Eden::Fastmem::RefusedWriteBeside);
            return last_refusal = "piece: blocked", counts.piece_blocked.fetch_add(1, std::memory_order_relaxed), false;
        }
        std::uintptr_t backing = state.start + first * GuestPage;
        if (!state.consistent) {
            backing = 0;
            for (std::size_t i = first; i < first + PiecePages; ++i) {
                if (!state.mapped[i]) continue;  // shown in line with the mapped ones
                const std::uintptr_t at = backing_base + std::uintptr_t(state.backing_pages[i] - 1) * GuestPage -
                                          (i - first) * GuestPage;
                if (!state.backing_pages[i] || (backing && at != backing))
                    return Window64Refused(Eden::Fastmem::RefusedScattered), last_refusal = "piece: scattered", counts.piece_scattered.fetch_add(1, std::memory_order_relaxed), false;
                backing = at;
            }
        }
        if (const std::size_t phase = (backing - backing_base) % Piece) {
            counts.misaligned_area[((address - reinterpret_cast<std::uintptr_t>(base)) >> 32) % 64].fetch_add(1, std::memory_order_relaxed);
            counts.misaligned_phase[phase / GuestPage % 4].fetch_add(1, std::memory_order_relaxed);
            return Window64Refused(Eden::Fastmem::RefusedMisaligned), last_refusal = "piece: misaligned", counts.piece_misaligned.fetch_add(1, std::memory_order_relaxed), false;
        }
        if (!state.small && !PageTablesLeft(window64_counts.small_regions.load(std::memory_order_relaxed))) {
            // (EglantinePS5) The regions shown in pieces longest ago give their page tables back
            // (shown again at their next fault): with the NVN direct renderer reading the game's
            // memory through the window, a racing game's race used every page table there was.
            int tables_before = -1, free_before = -1, gpu_tables = 0, gpu_free = 0;
#ifdef PS5_NATIVE
            (void)sceKernelGetPageTableStats(&tables_before, &free_before, &gpu_tables, &gpu_free);
#endif
            const std::uint64_t small_before = window64_counts.small_regions.load(std::memory_order_relaxed);
            EvictSmallRegions(region);
            if (!PageTablesLeft(window64_counts.small_regions.load(std::memory_order_relaxed))) {
                int tables = -1, free_now = -1;
#ifdef PS5_NATIVE
                (void)sceKernelGetPageTableStats(&tables, &free_now, &gpu_tables, &gpu_free);
#endif
                std::snprintf(cap_detail, sizeof(cap_detail),
                              "piece: no CPU page table left (CPU tables %d, free %d -> %d; GPU %d free %d; regions in pieces %llu -> %llu, %llu evicted so far)",
                              tables, free_before, free_now, gpu_tables, gpu_free, static_cast<unsigned long long>(small_before),
                              static_cast<unsigned long long>(window64_counts.small_regions.load(std::memory_order_relaxed)),
                              static_cast<unsigned long long>(small_evicted.load(std::memory_order_relaxed)));
                return Window64Refused(Eden::Fastmem::RefusedPieceCap), last_refusal = cap_detail, window64_counts.piece_cap.fetch_add(1, std::memory_order_relaxed), false;
            }
        }
        bool promote = false;
        const std::uintptr_t at = region_at + first * GuestPage;
        const std::size_t piece = first / PiecePages;
        // (EglantinePS5) The pieces beside this one that a fault of their own would show the same way
        // are shown with it, in one mapping (PieceRun): see RunOfPieces.
        std::size_t lo = piece, hi = piece + 1;
        Eden::Fastmem::window64_last_kind = !state.shown_pieces[piece] ? Eden::Fastmem::KindFirst
                                            : write && state.piece_protection[piece] == PROT_READ ? Eden::Fastmem::KindReadOnly
                                                                                                  : Eden::Fastmem::KindAgain;
        const bool reshow = !leak && Reshow();
        if (reshow) ForgetVoided(state, backing, region_at);
        Again again;  // (EDEN_FASTMEM64_AGAIN_RUN)
        if (reshow && AgainRun() && state.pieces[piece]) {
            if (write && state.piece_protection[piece] == PROT_READ) {
                again.read_only = true;
            } else {
                const std::size_t in = backing % 0x10000 / Piece;  // (the backing begins on 2 MiB: its place in the 64 KiB unit)
                again.lo = piece - std::min(piece, in);
                again.hi = std::min(Pieces, piece + 0x10000 / Piece - in);
            }
        }
        if (!leak) RunOfPieces(state, piece, backing, writable, lo, hi, again);
        const auto trim = [&] {  // (to what one mapping can show)
            if (!reshow || hi - lo <= 1) return;
            std::size_t before = piece - lo, after = hi - 1 - piece;
            Common::GuestPieceRun(backing, &before, &after);
            lo = piece - before, hi = piece + 1 + after;
        };
        trim();
        if (hi - lo > 1) {
            if (Common::AliasGuestPages(backing - (piece - lo) * Piece, region_at + lo * Piece, region_at, hi - lo, writable, write,
                                        &promote)) {
                counts.piece_runs.fetch_add(1, std::memory_order_relaxed);
                counts.run_pieces.fetch_add(hi - lo - 1, std::memory_order_relaxed);
            } else {
                lo = piece, hi = piece + 1, promote = false;  // (one piece, as before: a write to a slot to promote, say)
            }
        }
        if (hi - lo == 1 && !Common::AliasGuestPage(backing, at, region_at, writable, write, &promote)) {
            // (EglantinePS5) The promotion voids the region whole (DropSlotAliases) only when the slot had an entry
            // for it: shown nothing of it yet, the region's other slots' pieces stay mapped, and stay in `pieces` so
            // that Protect still write-protects them for GPU write tracking (they were forgotten here, and writes
            // through them went untracked). Every mapping in the window is made under `mutex` (held): an entry
            // there before the promotion and gone after it means the region was voided meanwhile.
            if (promote && promote_later != nullptr) {
                *promote_later = backing;  // (EDEN_FASTMEM64_PROMOTE_OUT: Fault asks for it, and comes back)
                return false;
            }
            const bool had_entry = promote && Common::GuestAliasShown(backing, region_at);
            if (!promote || !Promote(backing, write))
                return Window64Refused(!write && Common::GuestSlotIsFine(backing) ? Eden::Fastmem::RefusedSlotFine : Eden::Fastmem::RefusedSlot),
                       last_refusal = "piece: slot", counts.piece_slot.fetch_add(1, std::memory_order_relaxed), false;
            promoted_here = true;
            if (had_entry && !Common::GuestAliasShown(backing, region_at)) state.pieces.reset();  // voided: shown again by faults
            promote = false;
            bool in_run = false;
            if (reshow) {
                RunOfPieces(state, piece, backing, writable, lo, hi, again);
                trim();
                in_run = hi - lo > 1 && Common::AliasGuestPages(backing - (piece - lo) * Piece, region_at + lo * Piece, region_at,
                                                                hi - lo, writable, write, &promote);
                if (in_run) {
                    counts.piece_runs.fetch_add(1, std::memory_order_relaxed);
                    counts.run_pieces.fetch_add(hi - lo - 1, std::memory_order_relaxed);
                } else {
                    lo = piece, hi = piece + 1, promote = false;
                }
            }
            if (!in_run && !Common::AliasGuestPage(backing, at, region_at, writable, write, &promote))
                return Window64Refused(!write && Common::GuestSlotIsFine(backing) ? Eden::Fastmem::RefusedSlotFine : Eden::Fastmem::RefusedSlot),
                       last_refusal = "piece: slot", counts.piece_slot.fetch_add(1, std::memory_order_relaxed), false;
        }
        if (!state.small) {
            state.small = true;
            window64_counts.small_regions.fetch_add(1, std::memory_order_relaxed);
            state.small_turn = small_order.Add(region, [this](auto... entry) { return SmallNow(entry...); });
        }
        for (std::size_t p = lo; p < hi; ++p) {
            if (p != piece && state.pieces[p]) Eden::Fastmem::window64_times.again_pieces.fetch_add(1, std::memory_order_relaxed);
            state.pieces.set(p);
            state.shown_pieces.set(p);
            state.piece_slot[p] = static_cast<std::uint32_t>(backing >> 21) + 1;  // (a run lies in one slot: RunOfPieces)
            state.piece_protection[p] = static_cast<std::uint8_t>(writable ? PROT_READ | PROT_WRITE : PROT_READ);
        }
        if (std::find_if(state.piece_backings.begin(), state.piece_backings.end(),
                         [backing](std::uintptr_t b) { return (b >> 21) == (backing >> 21); }) == state.piece_backings.end())
            state.piece_backings.push_back(backing);
        window64_counts.pieces.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // (EglantinePS5) EDEN_FASTMEM64_PIECE_RUN=<n> (default 32, at most 128; 1 = one piece a fault, as before): how many
    // 16 KiB pieces one fault may show. A region the guest maps only in part (most of a racing game's: of ~200k window
    // faults of a 2P race-start run, 198k showed one piece, 139k of them in such regions, ~3k a whole region) took a fault
    // for each 16 KiB it touched: the game streaming through fresh course data took 13,197 faults in one 400 ms frame
    // (bench-lc-1p frame 517, 82 ms in the handler, the kernel's signal delivery on top), and with every core faulting
    // they queue on the window's lock (frames of 120-260 faults spent 0.2-1.6 ms each in the handler).
    static std::size_t PieceRun() {
        static const std::size_t run = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_PIECE_RUN");
            const long n = value != nullptr ? std::strtol(value, nullptr, 10) : 32;
            return static_cast<std::size_t>(std::clamp<long>(n, 1, static_cast<long>(Pieces)));
        }();
        return run;
    }
    // The run [lo, hi) of the region's pieces around `piece` (shown at `backing`, `writable`) that can be shown with it:
    // not shown yet, all four pages mapped (a piece that holds unmapped pages is shown only by a fault of its own), none
    // read-blocked, the same writability (a write-blocked page makes a piece read-only, as its own read fault would), in
    // line with it in the backing and in the same 2 MiB slot there. Upward first: first touches mostly run up.
    // `again`: pieces noted as shown that may join all the same (EDEN_FASTMEM64_AGAIN_RUN): those in [lo, hi), or those shown read-only.
    struct Again {
        std::size_t lo = 0, hi = 0;
        bool read_only = false;
    };
    void RunOfPieces(const State& state, std::size_t piece, std::uintptr_t backing, bool writable, std::size_t& lo,
                     std::size_t& hi, const Again& again) const {
        const std::size_t cap = PieceRun();
        if (cap <= 1) return;
        const auto fits = [&](std::size_t other) {
            if (state.pieces[other] && !(other >= again.lo && other < again.hi) &&
                !(again.read_only && state.piece_protection[other] == PROT_READ))
                return false;
            const std::uintptr_t want = other > piece ? backing + (other - piece) * Piece : backing - (piece - other) * Piece;
            if ((want >> 21) != (backing >> 21)) return false;
            bool other_writable = true;
            for (std::size_t i = other * PiecePages; i < (other + 1) * PiecePages; ++i) {
                if (!state.mapped[i] || state.read_blocked[i]) return false;
                other_writable &= !state.write_blocked[i];
                if (!state.consistent &&
                    (!state.backing_pages[i] ||
                     backing_base + std::uintptr_t(state.backing_pages[i] - 1) * GuestPage != want + (i - other * PiecePages) * GuestPage))
                    return false;
            }
            return other_writable == writable;
        };
        while (hi < Pieces && hi - lo < cap && fits(hi)) ++hi;
        while (lo > 0 && hi - lo < cap && piece - lo < cap / 4 && fits(lo - 1)) --lo;
    }
    Eden::Fastmem::PieceOrder small_order; // regions in pieces, oldest first (piece_order.h). Window mutex held.
    bool SmallNow(std::uint32_t region, std::uint32_t turn) const {
        const auto it = regions.find(region);
        return it != regions.end() && it->second.small && it->second.small_turn == turn;
    }
    char cap_detail[256]{};
    std::atomic<std::uint64_t> small_evicted{0};
    void EvictSmallRegions(std::uint32_t keep) {
        small_order.Oldest(64, 4096, keep, [this](auto... entry) { return SmallNow(entry...); }, [this](std::uint32_t region) {
            Drop(region, regions.find(region)->second, window64_counts.drop_protect);
            small_evicted.fetch_add(1, std::memory_order_relaxed);
        });
    }
    template <class Each>
    void ForRegions(std::size_t offset, std::size_t length, Each&& each) {
        if (offset >= Window64Bytes || !length) return;
        const std::size_t end = std::min(offset + length, Window64Bytes);
        for (std::size_t region = offset / Region; region * Region < end; ++region) {
            const std::size_t first = std::max(offset, region * Region), last = std::min(end, (region + 1) * Region);
            each(static_cast<std::uint32_t>(region), (first - region * Region) / GuestPage, (last - first) / GuestPage, first);
        }
    }
    // (EglantinePS5) EDEN_FASTMEM64_PIECE_DROP (default 1; 0 = the whole region, as before): the guest's map or
    // unmap of pages in a region shown in 16 KiB pieces shows nothing again only where it changed: the pieces
    // shown over its pages, in one call from the first to the last (none shown there: no call). The region's
    // other pieces stay, and with them the faults that would show them again: a racing game maps and
    // unmaps its course memory 16 KiB chunk after chunk while its other cores read the chunks beside them,
    // each map dropping the region they share (EDEN_FASTMEM64 drops: map=690 unmap=1021, aliases dropped
    // 14,935 and ~20k piece faults in ~10 s of a 2P race load, bench-mzp-2p).
    // Sound because every mapping in the window is made under `mutex`, held through a map or an unmap, and
    // a region in pieces never shown whole since its last drop shows only pieces in shown_pieces. A region
    // shown whole (or whole once, pieces over it) is dropped whole, as before.
    static bool PieceDrop() {
        static const bool on = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_PIECE_DROP");
            return value == nullptr || value[0] != '0';
        }();
        return on;
    }
    std::atomic<std::uint64_t> piece_drops{0}, piece_drops_none{0}, piece_drop_pieces{0};
    // (EglantinePS5) EDEN_FASTMEM64_VOID_MERGE (default 1; 0 = only the pieces dropped, as before): a piece drop's
    // reservation also covers the region's pieces on either side that show nothing (shown_pieces clear: nothing is
    // mapped there, the same invariant the drop relies on), so the reserved holes beside it become one map entry with
    // it. Each such reservation was an entry of its own beside the reserved entries already there, which the kernel
    // does not appear to join (EDEN_LIMITS vm_apart counts them): a soak (soakprobe6) grew from 53.9k to 100.4k map
    // entries in 70 minutes, 30k of it reserved entries (5.1k -> 35.3k) and the direct ones flat after the first half
    // hour (62k -> 65k), the reserved ones at ~0.5 a piece drop (57k piece voids). Same system calls (one, over a
    // longer range that holds only reservations besides).
    static bool VoidMerge() {
        static const bool on = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_VOID_MERGE");
            return value == nullptr || value[0] != '0';
        }();
        return on;
    }
    std::atomic<std::uint64_t> void_merged_pieces{0};
    // The guest pages [page, page + pages) of the region change: what the window shows over them goes.
    void DropPieces(std::uint32_t region, State& state, std::size_t page, std::size_t pages,
                    std::atomic<std::uint64_t>& why) {
        if (!PieceDrop() || !state.small || state.shown_whole || !pages) return Drop(region, state, why);
        const std::size_t first = page / PiecePages, last = (page + pages - 1) / PiecePages;  // pieces over the pages
        std::size_t lo = Pieces, hi = 0;
        for (std::size_t p = first; p <= last; ++p)
            if (state.shown_pieces[p]) lo = std::min(lo, p), hi = p + 1;
        if (lo >= hi) {
            piece_drops_none.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        std::size_t void_lo = lo, void_hi = hi;
        if (VoidMerge()) {
            while (void_lo > 0 && !state.shown_pieces[void_lo - 1]) --void_lo;
            while (void_hi < Pieces && !state.shown_pieces[void_hi]) ++void_hi;
            if (void_hi - void_lo != hi - lo)
                void_merged_pieces.fetch_add((void_hi - void_lo) - (hi - lo), std::memory_order_relaxed);
        }
        Common::VoidGuestWindowPieces(RegionAt(region) + void_lo * Piece, (void_hi - void_lo) * Piece);
        std::array<std::uint32_t, Pieces> gone;  // the slots that showed the pieces voided
        std::size_t slots_gone = 0;
        for (std::size_t p = lo; p < hi; ++p) {
            if (state.shown_pieces[p]) {
                piece_drop_pieces.fetch_add(1, std::memory_order_relaxed);
                if (std::find(gone.begin(), gone.begin() + slots_gone, state.piece_slot[p]) == gone.begin() + slots_gone)
                    gone[slots_gone++] = state.piece_slot[p];
            }
            state.pieces.reset(p);
            state.shown_pieces.reset(p);
            state.piece_slot[p] = 0;
            state.piece_protection[p] = 0;
        }
        piece_drops.fetch_add(1, std::memory_order_relaxed);
        if (state.shown_pieces.none()) return Drop(region, state, why);  // nothing shown any more: entries go, no call
        // A slot none of whose pieces the region shows any more loses its entry for it (no call: nothing of it is
        // shown there), so that the slot's 32 entries (AliasesPerSlot) go to regions that show it.
        for (std::size_t i = 0; i < slots_gone && DropOnce(); ++i) {
            bool still = false;
            for (std::size_t p = 0; p < Pieces && !still; ++p) still = state.shown_pieces[p] && state.piece_slot[p] == gone[i];
            if (still) continue;
            const auto it = std::find_if(state.piece_backings.begin(), state.piece_backings.end(),
                                         [&](std::uintptr_t b) { return static_cast<std::uint32_t>(b >> 21) + 1 == gone[i]; });
            if (it == state.piece_backings.end()) continue;
            bool voided = true;
            (void)Common::DropGuestAlias(*it, RegionAt(region), &voided);
            state.piece_backings.erase(it);
        }
    }
    void Map(std::size_t offset, std::size_t host_offset, std::size_t length, std::uint8_t access) {
        std::lock_guard lock{mutex};
        ForRegions(offset, length, [&](std::uint32_t region, std::size_t page, std::size_t pages, std::size_t first) {
            auto& state = regions[region];
            DropPieces(region, state, page, pages, window64_counts.drop_map);
            const std::uintptr_t start = backing_base + host_offset + (first - offset) - (first - region * Region);
            if (state.mapped.none()) {
                state.start = start;
                state.consistent = true;
                state.backing_pages.reset();
            } else if (state.start != start && state.consistent) {
                state.consistent = false;
                state.backing_pages = std::make_unique<std::uint32_t[]>(RegionPages);
                for (std::size_t i = 0; i < RegionPages; ++i)
                    if (state.mapped[i])
                        state.backing_pages[i] = std::uint32_t((state.start + i * GuestPage - backing_base) / GuestPage + 1);
            }
            for (std::size_t i = page; i < page + pages; ++i) {
                if (!state.consistent)
                    state.backing_pages[i] = std::uint32_t((start + i * GuestPage - backing_base) / GuestPage + 1);
                state.mapped.set(i);
                state.read_blocked.set(i, !(access & Readable));
                state.write_blocked.set(i, !(access & Writable));
            }
        });
    }
    void Unmap(std::size_t offset, std::size_t length) {
        std::lock_guard lock{mutex};
        ForRegions(offset, length, [&](std::uint32_t region, std::size_t page, std::size_t pages, std::size_t) {
            const auto it = regions.find(region);
            if (it == regions.end()) return;
            DropPieces(region, it->second, page, pages, window64_counts.drop_unmap);
            for (std::size_t i = page; i < page + pages; ++i) {
                it->second.mapped.reset(i);
                if (it->second.backing_pages) it->second.backing_pages[i] = 0;
            }
            if (it->second.mapped.none()) {
                // (EglantinePS5) Its record goes: so do its slots' entries (and what it may still show) first.
                if (it->second.small || it->second.shown_whole) Drop(region, it->second, window64_counts.drop_unmap);
                regions.erase(it);
            }
        });
    }
    // (EglantinePS5) EDEN_FASTMEM64_PROTECT_RUN (default 1; 0 = one call a piece, as before): neighbouring pieces that get
    // the same protection get it in one mprotect. A party game's textures lie in regions shown in pieces, and
    // write-protecting them for GPU write tracking took a call for each 16 KiB, 17-31 us each: 22-213 ms of the frames
    // that load a scene (runs/jam384, "write protection" of the new textures). A refused run is done piece by piece.
    static bool ProtectRuns() {
        static const bool on = [] {
            const char* value = std::getenv("EDEN_FASTMEM64_PROTECT_RUN");
            return value == nullptr || value[0] != '0';
        }();
        return on;
    }
    // Pieces [lo, hi) of a region, all shown, to `protection`. Window mutex held. False: refused.
    static bool ProtectPieces(std::uintptr_t region_at, std::size_t lo, std::size_t hi, int protection) {
        const auto call = [&](std::size_t from, std::size_t to) {
            window64_counts.protect_calls.fetch_add(1, std::memory_order_relaxed);
            return mprotect(reinterpret_cast<void*>(region_at + from * Piece), (to - from) * Piece, protection) == 0;
        };
        window64_counts.protect_pieces.fetch_add(hi - lo, std::memory_order_relaxed);
        if (call(lo, hi)) return true;
        if (hi - lo == 1) return false;
        window64_counts.protect_split.fetch_add(1, std::memory_order_relaxed);
        for (std::size_t piece = lo; piece < hi; ++piece)
            if (!call(piece, piece + 1)) return false;
        return true;
    }
    void Protect(std::size_t offset, std::size_t length, std::uint8_t access) {
        std::lock_guard lock{mutex};
        ForRegions(offset, length, [&](std::uint32_t region, std::size_t page, std::size_t pages, std::size_t) {
            const auto it = regions.find(region);
            if (it == regions.end()) return;
            State& state = it->second;
            // A region shown in pieces changes only the pieces the pages are in: GPU write tracking
            // protects pages hundreds of times a second.
            if (!state.small && access != (Readable | Writable)) Drop(region, state, window64_counts.drop_protect);
            for (std::size_t i = page; i < page + pages; ++i) {
                state.read_blocked.set(i, !(access & Readable));
                state.write_blocked.set(i, !(access & Writable));
            }
            if (!state.small) return;
            const auto region_at = RegionAt(region);
            const bool runs = ProtectRuns();
            std::size_t run = 0, run_end = 0;  // the pieces [run, run_end) waiting for one call, to run_protection
            int run_protection = 0;
            const auto flush = [&] {
                const bool ok = run == run_end || ProtectPieces(region_at, run, run_end, run_protection);
                run = run_end = 0;
                return ok;
            };
            for (std::size_t piece = page / PiecePages; piece * PiecePages < page + pages; ++piece) {
                if (!state.pieces[piece]) continue;
                bool readable = true, writable = true;
                for (std::size_t i = piece * PiecePages; i < (piece + 1) * PiecePages; ++i) {
                    if (!state.mapped[i]) continue;  // an unmapped page's bits are stale
                    readable &= !state.read_blocked[i];
                    writable &= !state.write_blocked[i];
                }
                // A piece only becomes more permissive through a fault (ShowPiece), never here.
                const int shown = state.piece_protection[piece];
                const int protection = !readable ? PROT_NONE : writable ? shown : PROT_READ;
                if (protection == shown) continue;
                state.piece_protection[piece] = static_cast<std::uint8_t>(protection);
                const bool joins = runs && run_end == piece && run != run_end && protection == run_protection;
                if (!joins) {
                    if (!flush()) return Drop(region, state, window64_counts.drop_protect);
                    run = piece;
                    run_protection = protection;
                }
                run_end = piece + 1;
            }
            if (!flush()) return Drop(region, state, window64_counts.drop_protect);
            // (EglantinePS5) EDEN_FASTMEM64_REGROW: the region's last block went: shown whole again (Regrow).
            if (access == (Readable | Writable)) (void)Regrow(region, state);
        });
    }
    // From the fault handler (a JIT thread, which never holds `mutex` while it runs guest code).
    // A region whose only blocked pages are write-blocked (GPU write tracking) is shown read-only:
    // reads go direct and a write faults again, to the page-table path that tracks it.
    // (EglantinePS5) EDEN_FASTMEM64_PROMOTE_OUT: where the slot needs memory first, it gets it here, outside the lock. The guest may map or
    // unmap there meanwhile, or the service change the slot again: nothing found before is used after. The last try is made under the lock.
    bool Fault(std::uintptr_t address, bool write) {
        bool promoted = false;
        for (int tries = 0;; ++tries) {
            std::uintptr_t wanted = 0;
            if (FaultOnce(address, write, PromoteOut() && tries < 4 ? &wanted : nullptr, promoted)) return true;
            if (wanted == 0) return false;
            if (!Promote(wanted, write)) {
                Window64Refused(Eden::Fastmem::RefusedSlot);
                window64_counts.piece_slot.fetch_add(1, std::memory_order_relaxed);
                window64_counts.refused_why[Eden::Fastmem::RefusedSlot].fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            Eden::Fastmem::window64_times.promotes_out.fetch_add(1, std::memory_order_relaxed);
            promoted = true;
        }
    }
    bool FaultOnce(std::uintptr_t address, bool write, std::uintptr_t* wanted, bool promoted) {
        const auto at = reinterpret_cast<std::uintptr_t>(base);
        if (address < at || address >= at + Window64Bytes) return false;
        const auto region = static_cast<std::uint32_t>((address - at) / Region);
        LockForFault();
        std::lock_guard lock{mutex, std::adopt_lock};
        promoted_here = promoted;
        promote_later = wanted;
        struct Later { std::uintptr_t*& later; ~Later() { later = nullptr; } } later_over{promote_later};  // (before the lock goes)
        auto& counts = window64_counts;
        const auto it = regions.find(region);
        if (it == regions.end())
            return Window64Refused(Eden::Fastmem::RefusedNoRegion), counts.refused_why[Eden::Fastmem::RefusedNoRegion].fetch_add(1, std::memory_order_relaxed),
                   counts.no_region.fetch_add(1, std::memory_order_relaxed), false;
        State& state = it->second;
        const auto refuse = [&](std::atomic<std::uint64_t>& count, unsigned from) {
            if (ShowPiece(region, state, address, write)) {
                Eden::Fastmem::window64_last_path = static_cast<std::uint8_t>(2 | (promoted_here ? 4 : 0));
                counts.pieces_from[from].fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if (promote_later != nullptr && *promote_later != 0) return false;  // (not refused: Fault comes back)
            count.fetch_add(1, std::memory_order_relaxed);
            counts.refused_why[Eden::Fastmem::window64_last_refusal % Eden::Fastmem::RefusalKinds].fetch_add(1, std::memory_order_relaxed);
            return false;
        };
        // (EglantinePS5) EDEN_FASTMEM64_WHOLE_PARTIAL: a region the guest maps only in part may be shown whole too
        // (WholePartial says when); the access bits of its unmapped pages are stale and not looked at.
        const bool partial = !state.mapped.all();
        if (partial && !WholePartial(state)) return refuse(counts.partial, 0);
        if (!state.consistent) return refuse(counts.inconsistent, 1);
        if (partial ? (state.read_blocked & state.mapped).any() : state.read_blocked.any()) return refuse(counts.blocked, 2);
        const bool writable = partial ? (state.write_blocked & state.mapped).none() : state.write_blocked.none();
        if (write && !writable) return refuse(counts.blocked_write, 3);
        if ((state.start - backing_base) % Region) return refuse(counts.unaligned, 4);
        bool promote = false;
        bool shown = Common::AliasGuestSlot(state.start, RegionAt(region), writable, write, &promote, address - RegionAt(region));
        if (!shown && promote && promote_later != nullptr) {
            *promote_later = state.start + (address - RegionAt(region));
            return false;
        }
        if (!shown && promote && Promote(state.start + (address - RegionAt(region)), write)) {
            promote = false;
            promoted_here = true;
            shown = Common::AliasGuestSlot(state.start, RegionAt(region), writable, write, &promote, address - RegionAt(region));
        }
        if (!shown) return refuse(counts.slot_refused, 5);
        state.shown_whole = true;
        if (state.small) {
            if (partial) ForgetOtherSlots(region, state);  // (EDEN_FASTMEM64_WHOLE_PARTIAL only: the default path as before)
            state.small = false;
            state.pieces.reset();
            state.piece_backings.clear();
            counts.small_regions.fetch_sub(1, std::memory_order_relaxed);
        }
        counts.whole.fetch_add(1, std::memory_order_relaxed);
        if (partial) counts.whole_partial.fetch_add(1, std::memory_order_relaxed);
        if (!writable) counts.read_only.fetch_add(1, std::memory_order_relaxed);
        Eden::Fastmem::window64_last_path = static_cast<std::uint8_t>(1 | (promoted_here ? 4 : 0));
        return true;
    }
    // A fault in the window from code other than the JIT's (the NVN direct renderer's front end and
    // replay read the game's objects at arena + address): there is no page-table path to fall back
    // to, so the page has to be shown. What Fault refuses for a read of a slot without a block of
    // its own in pieces (a Fine slot, or a Zero or Shared one beside write-blocked pages) is shown
    // once the slot has a block: it is promoted as a write would, and Fault is asked again.
    // False, with the reason in `why`, for a page that still cannot be shown (not mapped by the
    // guest, backing off 16 KiB or scattered, write-blocked for a write, no page table left).
    bool FaultStrict(std::uintptr_t address, bool write, const char** why) {
        const auto at = reinterpret_cast<std::uintptr_t>(base);
        *why = "outside the window";
        if (address < at || address >= at + Window64Bytes) return false;
        const auto region = static_cast<std::uint32_t>((address - at) / Region);
        std::uintptr_t backing = 0;
        {
            std::lock_guard lock{mutex};
            const auto it = regions.find(region);
            *why = "nothing mapped in the region";
            if (it == regions.end()) return false;
            State& state = it->second;
            const std::size_t page = (address - RegionAt(region)) / GuestPage;
            *why = "page not mapped by the guest";
            if (!state.mapped[page]) return false;
            *why = "page read-blocked";
            if (state.read_blocked[page]) return false;
            *why = "page write-blocked (tracked) for a write";
            if (write && state.write_blocked[page]) return false;
            backing = state.consistent ? state.start + page * GuestPage
                      : state.backing_pages[page] ? backing_base + std::uintptr_t(state.backing_pages[page] - 1) * GuestPage
                                                  : 0;
            *why = "page without backing";
            if (!backing) return false;
        }
        strict_promotions.fetch_add(Common::GuestSlotOwn(backing) ? 1 : 0, std::memory_order_relaxed);
        last_refusal = "the region as a whole";
        if (Fault(address, write)) {
            strict_shown.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        *why = last_refusal;
        {
            // The piece's four guest pages: mapped, and where each lies in the backing (offset from
            // the backing's start, in 4 KiB pages; -1 none): which memory is out of step, and how.
            std::lock_guard lock{mutex};
            if (const auto it = regions.find(region); it != regions.end()) {
                const State& state = it->second;
                const std::size_t first = (address - RegionAt(region)) / Piece * PiecePages;
                long long pages[PiecePages];
                for (std::size_t i = 0; i < PiecePages; ++i) {
                    const std::size_t page = first + i;
                    pages[i] = !state.mapped[page] ? -2
                               : state.consistent ? static_cast<long long>((state.start - backing_base) / GuestPage + page)
                               : state.backing_pages[page] ? static_cast<long long>(state.backing_pages[page] - 1) : -1;
                }
                std::snprintf(strict_detail, sizeof(strict_detail), "%s; backing pages %lld %lld %lld %lld (-2 unmapped)",
                              last_refusal, pages[0], pages[1], pages[2], pages[3]);
                *why = strict_detail;
            }
        }
        if (!write) return false;
        // A write to a page that is not tracked itself, in 16 KiB the console can only protect as
        // one: the piece is shown read-write, and the tracked pages beside the written one are
        // noted as written (TakeLeaks: their tracker hears of it from the thread once it is out
        // of the handler, takes them as changed and tracks them again when it has read them).
        std::lock_guard lock{mutex};
        const auto it = regions.find(region);
        if (it == regions.end()) return false;
        State& state = it->second;
        const std::size_t page = (address - RegionAt(region)) / GuestPage;
        if (!state.mapped[page] || state.write_blocked[page]) return false;
        if (!ShowPiece(region, state, address, true, true)) return false;
        Eden::Fastmem::window64_last_path = 2 | 8;
        const std::size_t first = page / PiecePages * PiecePages;
        for (std::size_t i = first; i < first + PiecePages; ++i) {
            if (!state.mapped[i] || !state.write_blocked[i]) continue;
            const std::uint64_t guest = (std::uint64_t(region) * Region) + i * GuestPage;
            const std::uint64_t slot = leak_end.load(std::memory_order_relaxed);
            if (slot - leak_begin.load(std::memory_order_relaxed) < leaks.size()) {
                leaks[slot % leaks.size()] = guest;
                leak_end.store(slot + 1, std::memory_order_release);
            } else {
                leaks_lost.fetch_add(1, std::memory_order_relaxed);
            }
        }
        strict_leaks.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // (EglantinePS5) A host-code access FaultStrict could not show (a piece out of step with the
    // backing, scattered, a slot without a mapping, no page table left): where its page lies in the
    // backing, for the access to be made there (headless/window_step.h: the faulting thread's pointer
    // register is moved by `delta` for one instruction). [lo, hi) is the window range `delta` holds
    // for: the page and, within 64 bytes of the access (an access of up to 64 bytes may reach that
    // far), the page beside it, which must then be mapped in line in the backing or not be mapped by
    // the guest at all. `tracked`: a write-tracked page in the range may take a write (the caller
    // notes the range written, NoteWritten). False, with the reason, when the page is not
    // mapped, has no backing, is read-blocked, or is write-blocked for a write.
    bool Redirect(std::uintptr_t address, bool write, std::int64_t* delta, std::uintptr_t* lo, std::uintptr_t* hi,
                  bool* tracked, const char** why) {
        const auto at = reinterpret_cast<std::uintptr_t>(base);
        *tracked = false;
        *why = "outside the window";
        if (address < at || address >= at + Window64Bytes) return false;
        enum : int { Unmapped = 0, Mapped = 1, ReadBlocked = 2, WriteBlocked = 4 };
        // A window page: whether the guest maps it, how, and where it lies in the backing (0: nowhere).
        const auto page_at = [&](std::uintptr_t window_page, std::uintptr_t* backing) {
            *backing = 0;
            if (window_page < at || window_page >= at + Window64Bytes) return int{Unmapped};
            const auto region = static_cast<std::uint32_t>((window_page - at) / Region);
            const auto it = regions.find(region);
            if (it == regions.end()) return int{Unmapped};
            const State& state = it->second;
            const std::size_t page = (window_page - RegionAt(region)) / GuestPage;
            if (!state.mapped[page]) return int{Unmapped};
            *backing = state.consistent ? state.start + page * GuestPage
                       : state.backing_pages[page] ? backing_base + std::uintptr_t(state.backing_pages[page] - 1) * GuestPage
                                                   : 0;
            return Mapped | (state.read_blocked[page] ? ReadBlocked : 0) | (state.write_blocked[page] ? WriteBlocked : 0);
        };
        constexpr std::uintptr_t Reach = 64;
        const std::uintptr_t page = address & ~std::uintptr_t(GuestPage - 1);
        std::lock_guard lock{mutex};
        std::uintptr_t backing = 0;
        const int kind = page_at(page, &backing);
        *why = "page not mapped by the guest";
        if (!(kind & Mapped)) return false;
        *why = "page without backing";
        if (!backing) return false;
        *why = "page read-blocked";
        if (kind & ReadBlocked) return false;
        *why = "page write-blocked (tracked) for a write";
        if (write && (kind & WriteBlocked)) return false;
        // (A read of a tracked page: an instruction that reads and writes may have faulted as a read.)
        if (kind & WriteBlocked) *tracked = true;
        *delta = static_cast<std::int64_t>(backing - page);
        *lo = page;
        *hi = page + GuestPage;
        // The pages beside, where the access may reach them.
        for (const bool after : {false, true}) {
            if (after ? page + GuestPage - address > Reach : address - page >= Reach) continue;
            const std::uintptr_t beside = after ? page + GuestPage : page - GuestPage;
            std::uintptr_t beside_backing = 0;
            const int beside_kind = page_at(beside, &beside_backing);
            if (!(beside_kind & Mapped)) continue;  // (the guest's own access would fault there)
            *why = "the page beside lies apart in the backing";
            if (!beside_backing || beside_backing - beside != backing - page) return false;
            *why = "the page beside is read-blocked";
            if (beside_kind & ReadBlocked) return false;
            if (beside_kind & WriteBlocked) *tracked = true;
            if (after) *hi = beside + GuestPage;
            else *lo = beside;
        }
        // The slots behind the range get blocks of their own now, as for FaultStrict (the access
        // itself would promote them as it faulted on the backing, which it may do too).
        for (std::uintptr_t window_page = *lo; window_page < *hi; window_page += GuestPage)
            if (page_at(window_page, &backing) & Mapped) (void)Common::GuestSlotOwn(backing);
        redirects.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // (EglantinePS5) One guest page of the window for a host-code access that is made at its place in the backing
    // (headless/window_redo.h), whatever the pages beside it: `backing`, and `tracked` when it is write-tracked
    // (its write is to be noted, NoteWritten). False, with the reason, as Redirect.
    bool Page(std::uintptr_t address, bool write, std::uintptr_t* backing, bool* tracked, const char** why) {
        const auto at = reinterpret_cast<std::uintptr_t>(base);
        *why = "outside the window";
        if (address < at || address >= at + Window64Bytes) return false;
        {
            std::lock_guard lock{mutex};
            const auto region = static_cast<std::uint32_t>((address - at) / Region);
            const auto it = regions.find(region);
            *why = "page not mapped by the guest";
            if (it == regions.end()) return false;
            const State& state = it->second;
            const std::size_t page = (address - RegionAt(region)) / GuestPage;
            if (!state.mapped[page]) return false;
            *why = "page read-blocked";
            if (state.read_blocked[page]) return false;
            *why = "page write-blocked (tracked) for a write";
            if (write && state.write_blocked[page]) return false;
            *why = "page without backing";
            *backing = state.consistent ? state.start + page * GuestPage
                       : state.backing_pages[page] ? backing_base + std::uintptr_t(state.backing_pages[page] - 1) * GuestPage
                                                   : 0;
            if (!*backing) return false;
            *tracked = state.write_blocked[page];
        }
        (void)Common::GuestSlotOwn(*backing);
        redirects.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // (EglantinePS5) Write-tracked guest pages beside one host code wrote through the backing (Redirect):
    // their trackers take them as written, as for FaultStrict's leaks. From a signal handler (it
    // takes the window's lock, as FaultStrict does).
    void NoteWritten(std::uintptr_t window_address) {
        const auto at = reinterpret_cast<std::uintptr_t>(base);
        if (window_address < at || window_address >= at + Window64Bytes) return;
        std::lock_guard lock{mutex};
        const std::uint64_t guest = (window_address - at) & ~std::uint64_t(GuestPage - 1);
        const std::uint64_t slot = leak_end.load(std::memory_order_relaxed);
        if (slot - leak_begin.load(std::memory_order_relaxed) < leaks.size()) {
            leaks[slot % leaks.size()] = guest;
            leak_end.store(slot + 1, std::memory_order_release);
        } else {
            leaks_lost.fetch_add(1, std::memory_order_relaxed);
        }
    }
    std::atomic<std::uint64_t> redirects{0};
    // Guest pages (4 KiB each) FaultStrict opened beside a written one, oldest first. Not from a
    // fault handler: it takes the window's lock.
    std::size_t TakeLeaks(std::uint64_t* out, std::size_t max) {
        std::lock_guard lock{mutex};
        std::size_t count = 0;
        std::uint64_t begin = leak_begin.load(std::memory_order_relaxed);
        const std::uint64_t end = leak_end.load(std::memory_order_acquire);
        while (begin != end && count < max) out[count++] = leaks[begin++ % leaks.size()];
        leak_begin.store(begin, std::memory_order_release);
        return count;
    }
    std::array<std::uint64_t, 1024> leaks{};
    std::atomic<std::uint64_t> leak_begin{0}, leak_end{0}, leaks_lost{0}, strict_leaks{0};
    std::atomic<std::uint64_t> strict_shown{0}, strict_promotions{0};
    char strict_detail[448]{};
    // (EglantinePS5, measurement) EDEN_FASTMEM64_SHAPE=1: what the window shows now, as Window64 knows it (a slot's
    // change voids a region without telling it, so "whole" may count a few regions that show nothing until their next
    // fault): regions shown whole (and of those read-only, partly mapped), regions in pieces and the pieces they show,
    // and how many of those could be shown whole now (all pages unblocked) or under EDEN_FASTMEM64_WHOLE_PARTIAL=256
    // (half mapped or more), with what they map. TLB reach: a whole region is one 2 MiB entry, a piece one 16 KiB
    // entry (four 4 KiB ones where the CPU does not join them). Walks every region under the lock (every 5 s).
    void Shape(char* out, std::size_t size) {
        std::uint64_t whole = 0, whole_ro = 0, whole_partial_now = 0, small = 0, pieces = 0, could_whole = 0,
                      could_whole_pieces = 0, could_partial = 0, could_partial_pieces = 0, mapped_whole = 0, mapped_small = 0;
        {
            std::lock_guard lock{mutex};
            for (const auto& [region, state] : regions) {
                const std::size_t mapped = state.mapped.count();
                if (state.shown_whole && !state.small) {
                    ++whole;
                    mapped_whole += mapped;
                    whole_ro += (state.write_blocked & state.mapped).any() ? 1 : 0;
                    whole_partial_now += mapped != RegionPages ? 1 : 0;
                    continue;
                }
                if (!state.small) continue;
                const std::size_t shown = state.pieces.count();
                ++small;
                pieces += shown;
                mapped_small += mapped;
                const bool shape = state.consistent && state.start && (state.start - backing_base) % Region == 0 &&
                                   (state.read_blocked & state.mapped).none() && (state.write_blocked & state.mapped).none();
                if (shape && mapped == RegionPages) ++could_whole, could_whole_pieces += shown;
                else if (shape && mapped >= RegionPages / 2) ++could_partial, could_partial_pieces += shown;
            }
        }
        std::snprintf(out, size,
                      "EDEN_FASTMEM64_SHAPE whole=%llu (%llu MiB mapped, read_only=%llu partly_mapped=%llu) small=%llu pieces=%llu "
                      "(%llu MiB shown, %llu MiB mapped) could_whole=%llu/%llu pieces could_whole_half_mapped=%llu/%llu pieces "
                      "switches: whole_partial=%zu (made %llu) regrow=%u (made %llu)",
                      static_cast<unsigned long long>(whole), static_cast<unsigned long long>(mapped_whole * GuestPage >> 20),
                      static_cast<unsigned long long>(whole_ro), static_cast<unsigned long long>(whole_partial_now),
                      static_cast<unsigned long long>(small), static_cast<unsigned long long>(pieces),
                      static_cast<unsigned long long>(pieces * Piece >> 20), static_cast<unsigned long long>(mapped_small * GuestPage >> 20),
                      static_cast<unsigned long long>(could_whole), static_cast<unsigned long long>(could_whole_pieces),
                      static_cast<unsigned long long>(could_partial), static_cast<unsigned long long>(could_partial_pieces),
                      WholePartialPages(), static_cast<unsigned long long>(window64_counts.whole_partial.load(std::memory_order_relaxed)),
                      RegrowCap(), static_cast<unsigned long long>(window64_counts.regrown.load(std::memory_order_relaxed)));
    }
    void* reserved = nullptr;  // the window with its guards
    std::size_t reserved_bytes = 0;
    bool Create() {
#ifdef PS5_NATIVE
        (void)sceKernelEnableDmemAliasing();
        // Above the guest's own memory (0x80_0000_0000) and never in RADV's device-memory range
        // [0x40_0000_0000, 0x80_0000_0000), where it maps with fixed addresses.
        const auto reserve = [](std::size_t bytes) -> void* {
            void* at = reinterpret_cast<void*>(0xa000000000ull);
            if (sceKernelReserveVirtualRange(&at, bytes, 0, Region) != 0) return nullptr;
            if (reinterpret_cast<std::uintptr_t>(at) < 0x8000000000ull) {
                munmap(at, bytes);
                return nullptr;
            }
            return at;
        };
        TlbProbe();  // (EDEN_TLB_PROBE=1 only)
#else
        const auto reserve = [](std::size_t bytes) -> void* {
            void* const at = mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            return at == MAP_FAILED ? nullptr : at;
        };
#endif
        using Eden::Fastmem::Window64GuardLow, Eden::Fastmem::Window64GuardHigh;
        static_assert(Window64GuardLow % Region == 0);
        const char* const guard = std::getenv("EDEN_FASTMEM64_GUARD");
        if (!(guard && guard[0] == '0')) {
            reserved_bytes = Window64GuardLow + Window64Bytes + Window64GuardHigh;
            reserved = reserve(reserved_bytes);
        }
        window64_guarded = reserved != nullptr;
        if (!reserved) {
            reserved_bytes = Window64Bytes;
            reserved = reserve(reserved_bytes);
        }
        if (!reserved) return false;
        base = static_cast<std::uint8_t*>(reserved) + (window64_guarded ? Window64GuardLow : 0);
        window64_base = reinterpret_cast<std::uintptr_t>(base);
        if (eden_window_memory_range != nullptr) eden_window_memory_range(window64_base, Window64Bytes);
        return true;
    }
    ~Window64() {
        Eden::Fastmem::window64_fault.store(nullptr, std::memory_order_release);
        Eden::Fastmem::window64_fault_strict.store(nullptr, std::memory_order_release);
        Eden::Fastmem::window64_redirect.store(nullptr, std::memory_order_release);
        Eden::Fastmem::window64_page.store(nullptr, std::memory_order_release);
        Eden::Fastmem::window64_note_written.store(nullptr, std::memory_order_release);
        {
            std::lock_guard lock{mutex};
            for (auto& [region, state] : regions) Drop(region, state, window64_counts.drop_unmap);
            regions.clear();
        }
        if (reserved && munmap(reserved, reserved_bytes) != 0) std::abort();
        window64_guarded = false;
        if (eden_window_memory_range != nullptr) eden_window_memory_range(0, 0);
        window64_base = 0;
    }
};
std::atomic<Window64*> window64_current{nullptr};
bool Window64Fault(void* address, bool write) noexcept {
    Eden::Fastmem::window64_last_refusal = Eden::Fastmem::RefusedNot;
    auto* window = window64_current.load(std::memory_order_acquire);
    return window && window->Fault(reinterpret_cast<std::uintptr_t>(address), write);
}
std::size_t Window64TakeLeaks(std::uint64_t* out, std::size_t max) noexcept {
    auto* window = window64_current.load(std::memory_order_acquire);
    return window && window->leak_begin.load(std::memory_order_relaxed) != window->leak_end.load(std::memory_order_acquire)
               ? window->TakeLeaks(out, max)
               : 0;
}
// A window fault that Window64Fault refused, at a program counter outside the JIT's code.
bool Window64FaultStrict(void* address, bool write, const char** why) noexcept {
    auto* window = window64_current.load(std::memory_order_acquire);
    *why = "no window";
    return window && window->FaultStrict(reinterpret_cast<std::uintptr_t>(address), write, why);
}
// (EglantinePS5) Where a host-code access the window refused lies in the backing (Window64::Redirect).
bool Window64Redirect(void* address, bool write, std::int64_t* delta, std::uintptr_t* lo, std::uintptr_t* hi, bool* tracked,
                      const char** why) noexcept {
    auto* window = window64_current.load(std::memory_order_acquire);
    *why = "no window";
    *tracked = false;
    return window && window->Redirect(reinterpret_cast<std::uintptr_t>(address), write, delta, lo, hi, tracked, why);
}
bool Window64Page(void* address, bool write, std::uintptr_t* backing, bool* tracked, const char** why) noexcept {
    auto* window = window64_current.load(std::memory_order_acquire);
    *why = "no window";
    return window && window->Page(reinterpret_cast<std::uintptr_t>(address), write, backing, tracked, why);
}
void Window64NoteWritten(void* address) noexcept {
    if (auto* window = window64_current.load(std::memory_order_acquire))
        window->NoteWritten(reinterpret_cast<std::uintptr_t>(address));
}
} // namespace

namespace Eden::Fastmem {
void Request(bool enabled) noexcept { window_requested = enabled; }
bool Requested() noexcept { return window_requested; }
void RequestA64(bool enabled) noexcept { window64_requested = enabled; }
bool RequestedA64() noexcept { return window64_requested; }
// Why the window refused this thread's last fault (fastmem.h, Window64Refusal): for the JIT's fault callback.
extern "C" unsigned eden_window64_last_refusal() { return window64_last_refusal; }
extern "C" unsigned eden_window64_last_fault() { return window64_last_path | static_cast<unsigned>(window64_last_kind) << 8; }
std::uint64_t Window64Base() noexcept { return window64_base; }
bool Window64Guarded() noexcept { return window64_guarded; }
std::size_t TakeStrictWrites(std::uint64_t* pages, std::size_t max) noexcept { return Window64TakeLeaks(pages, max); }
void Window64Shape(char* out, std::size_t size) noexcept {
    if (size) out[0] = 0;
    static const bool on = [] {
        const char* value = std::getenv("EDEN_FASTMEM64_SHAPE");
        return value != nullptr && value[0] == '1';
    }();
    if (!on || size == 0) return;
    if (auto* window = window64_current.load(std::memory_order_acquire)) window->Shape(out, size);
}
// Page-reuse groups formed while blocks compile (headless/dynarmic/page_reuse_pass.inc).
extern "C" unsigned long long eden_page_reuse_groups __attribute__((weak));
extern "C" unsigned long long eden_fastmem_demotion_count() __attribute__((weak));
extern "C" unsigned long long eden_fastmem_repeat_count() __attribute__((weak));
extern "C" unsigned long long eden_jit_empty_invalidations() __attribute__((weak));
// The JIT's indirect branch cache (EDEN_JIT_IBC): sites, misses, hits and shared lookups.
extern "C" void eden_jit_ibc_counters(unsigned long long out[4]) __attribute__((weak));
// The window faults that showed memory, by who faulted (headless/fastmem_handler.cpp).
extern "C" void eden_window64_faults(unsigned long long out[6]) __attribute__((weak));
extern "C" void eden_window64_sites(char* out, std::size_t size, int most, int frame) __attribute__((weak));
// Host-code accesses the window could not show, made through the backing instead (headless/window_step.h).
extern "C" void eden_window64_steps(unsigned long long out[4]) __attribute__((weak));
// The same in a copy of the instruction (headless/window_redo.h).
extern "C" void eden_window64_redo(unsigned long long out[5]) __attribute__((weak));
void Window64Report(char* out, std::size_t size) noexcept {
    auto& c = window64_counts;
    std::uint64_t made = 0, dropped = 0, refused = 0;
    Common::GuestAliasCounts(&made, &dropped, &refused);
    const auto v = [](const std::atomic<std::uint64_t>& a) { return static_cast<unsigned long long>(a.load(std::memory_order_relaxed)); };
    std::snprintf(out, size,
                  "EDEN_FASTMEM64 whole=%llu pieces=%llu read_only=%llu promoted=%llu refused: no_region=%llu partial=%llu "
                  "inconsistent=%llu blocked=%llu blocked_write=%llu unaligned=%llu slot=%llu piece_cap=%llu "
                  "small_regions=%llu piece_refused: unmapped=%llu blocked=%llu scattered=%llu misaligned=%llu slot=%llu drops: map=%llu unmap=%llu protect=%llu aliases: made=%llu dropped=%llu refused=%llu piece_runs=%llu run_pieces=%llu",
                  v(c.whole), v(c.pieces), v(c.read_only), v(c.promoted), v(c.no_region), v(c.partial), v(c.inconsistent),
                  v(c.blocked), v(c.blocked_write), v(c.unaligned), v(c.slot_refused), v(c.piece_cap),
                  v(c.small_regions), v(c.piece_unmapped), v(c.piece_blocked), v(c.piece_scattered), v(c.piece_misaligned),
                  v(c.piece_slot), v(c.drop_map), v(c.drop_unmap), v(c.drop_protect),
                  static_cast<unsigned long long>(made), static_cast<unsigned long long>(dropped),
                  static_cast<unsigned long long>(refused), v(c.piece_runs), v(c.run_pieces));
    std::size_t used = std::strlen(out);
    if (&eden_page_reuse_groups != nullptr && used < size)
        used += std::snprintf(out + used, size - used, " reuse_groups=%llu", __atomic_load_n(&eden_page_reuse_groups, __ATOMIC_RELAXED));
    if (eden_fastmem_demotion_count != nullptr && used < size)
        used += std::snprintf(out + used, size - used, " demotions=%llu repeats=%llu", eden_fastmem_demotion_count(),
                             eden_fastmem_repeat_count ? eden_fastmem_repeat_count() : 0ULL);
    if (eden_jit_empty_invalidations != nullptr && used < size)
        used += std::snprintf(out + used, size - used, " empty_invalidations=%llu", eden_jit_empty_invalidations());
    // (EglantinePS5) EDEN_JIT_IBC: the branch sites with a slot of their own and the times a slot did not
    // answer; with EDEN_JIT_IBC_STATS=1 also the times one did and the shared dispatcher's lookups (else 0).
    if (eden_jit_ibc_counters != nullptr && used < size) {
        unsigned long long ibc[4]{};
        eden_jit_ibc_counters(ibc);
        used += std::snprintf(out + used, size - used, " ibc: sites=%llu misses=%llu hits=%llu shared=%llu", ibc[0], ibc[1],
                              ibc[2], ibc[3]);
    }
    if (used < size)
        used += std::snprintf(out + used, size - used, " misaligned_phase=%llu/%llu/%llu areas=", v(c.misaligned_phase[1]),
                              v(c.misaligned_phase[2]), v(c.misaligned_phase[3]));
    for (std::size_t area = 0; area < c.misaligned_area.size() && used < size; ++area)
        if (const auto n = v(c.misaligned_area[area]))
            used += std::snprintf(out + used, size - used, "%zx:%llu,", area, n);
    // (EglantinePS5, measurement) Why the pieces' regions were not shown whole, the regions in
    // pieces given up for their page tables (shown again piece by piece at their next faults), and
    // the faults that showed memory by who faulted, with the time inside the handler.
    if (used < size) {
        const auto* window = window64_current.load(std::memory_order_acquire);
        used += std::snprintf(out + used, size - used,
                              " pieces_from: partial=%llu inconsistent=%llu blocked=%llu blocked_write=%llu unaligned=%llu "
                              "slot=%llu evicted=%llu",
                              v(c.pieces_from[0]), v(c.pieces_from[1]), v(c.pieces_from[2]), v(c.pieces_from[3]),
                              v(c.pieces_from[4]), v(c.pieces_from[5]), window ? v(window->small_evicted) : 0ULL);
    }
    // (EglantinePS5, measurement) The refusals by what they mean for the site that faulted (fastmem.h,
    // Window64Refusal): a write to a protected page or beside one, a read of a Fine slot, ...; and the Fine
    // slots' pieces shown to reads (EDEN_FASTMEM64_FINE_PIECES).
    if (used < size) used += std::snprintf(out + used, size - used, " refused_why:");
    for (unsigned why = 1; why < Eden::Fastmem::RefusalKinds && used < size; ++why)
        if (const auto n = v(c.refused_why[why]))
            used += std::snprintf(out + used, size - used, " %s=%llu", Eden::Fastmem::Window64RefusalNames[why], n);
    if (used < size) {
        char fine[192];
        Common::GuestFinePiecesReport(fine, sizeof(fine));
        used += std::snprintf(out + used, size - used, " %s", fine);
    }
    if (eden_window64_faults != nullptr && used < size) {
        unsigned long long f[6]{};
        eden_window64_faults(f);
        used += std::snprintf(out + used, size - used, " shown_faults: jit=%llu (%.1f ms) host=%llu (%.1f ms)", f[0], f[1] / 1e6,
                              f[2], f[3] / 1e6);
    }
    // (EglantinePS5) Host-code accesses to pages the window cannot show, made through the backing for one
    // instruction (headless/window_step.h): done, refused (the process then ended), retried with another
    // register, and whether single steps work here (0 not tried yet, 1 yes, 2 no).
    if (eden_window64_steps != nullptr && used < size) {
        unsigned long long s[4]{};
        eden_window64_steps(s);
        used += std::snprintf(out + used, size - used, " host_steps: done=%llu refused=%llu retries=%llu works=%llu", s[0], s[1],
                              s[2], s[3]);
    }
    // (EglantinePS5) The same made in a copy of the instruction (headless/window_redo.h): on, made, of them on a copy
    // of two pages' bytes (locked ones), refused.
    if (eden_window64_redo != nullptr && used < size) {
        unsigned long long r[5]{};
        eden_window64_redo(r);
        used += std::snprintf(out + used, size - used, " host_redo: on=%llu done=%llu copied=%llu (locked %llu) refused=%llu",
                              r[4], r[0], r[1], r[2], r[3]);
    }
    // (EglantinePS5, measurement) The window's mapping system calls by kind (all threads / guest cores /
    // guest cores' ms), the voids EDEN_FASTMEM64_DROP_ONCE spared, and EDEN_FASTMEM64_PIECE_DROP's map and
    // unmap drops: in pieces (and the pieces voided), with nothing shown over the pages (no call), and
    // whole drops of regions that showed nothing any more (no call), and the empty pieces beside piece drops
    // their reservations took in too (EDEN_FASTMEM64_VOID_MERGE).
    if (used < size) {
        char calls[320];
        Common::GuestWindowCallReport(calls, sizeof(calls));
        const auto* window = window64_current.load(std::memory_order_acquire);
        used += std::snprintf(out + used, size - used, " map_calls: %s piece_drops=%llu/%llu none=%llu bare=%llu void_merged=%llu", calls,
                              window ? v(window->piece_drops) : 0ULL, window ? v(window->piece_drop_pieces) : 0ULL,
                              window ? v(window->piece_drops_none) : 0ULL, window ? v(window->drops_bare) : 0ULL,
                              window ? v(window->void_merged_pieces) : 0ULL);
    }
    // (EglantinePS5) EDEN_FASTMEM64_PROTECT_RUN: Protect's mprotect calls in regions in pieces / the pieces they were
    // for / the runs refused in one call.
    if (used < size)
        used += std::snprintf(out + used, size - used, " protect_runs=%llu/%llu/%llu", v(c.protect_calls),
                              v(c.protect_pieces), v(c.protect_split));
}
// (EglantinePS5, measurement) EDEN_FASTMEM64_PATH_STATS=1 (fastmem.h). The JIT's part is
// eden_fastmem_path_report (dynarmic, emit_x64_memory.cpp.inc); the faults are the handler's
// (headless/fastmem_handler.cpp): those the window served (JIT code, host code) and those it refused JIT
// code (the site then leaves the window: FastmemCallback), with the time inside the handler (the kernel's
// delivery of the signal and the return from it are not in it).
extern "C" int eden_fastmem_path_stats() __attribute__((weak));
extern "C" void eden_fastmem_path_report(char* out, std::size_t size, int most) __attribute__((weak));
extern "C" void eden_window64_refused_faults(unsigned long long out[2]) __attribute__((weak));
void Window64Paths(char* out, std::size_t size) noexcept {
    if (size) out[0] = 0;
    if (eden_fastmem_path_stats == nullptr || eden_fastmem_path_report == nullptr || !eden_fastmem_path_stats()) return;
    static unsigned long long last[8];
    static std::uint64_t last_ns;
    unsigned long long now[8]{};
    if (eden_window64_faults != nullptr) eden_window64_faults(now);
    if (eden_window64_refused_faults != nullptr) eden_window64_refused_faults(now + 6);
    const std::uint64_t now_ns = WindowCallNow();
    const double seconds = last_ns != 0 && now_ns > last_ns ? static_cast<double>(now_ns - last_ns) / 1e9 : 0.0;
    last_ns = now_ns;
    const auto per_s = [&](int i) { return seconds > 0 ? static_cast<double>(now[i] - last[i]) / seconds : 0.0; };
    // (faults a second, and ms in the handler a second)
    std::size_t used = static_cast<std::size_t>(std::snprintf(
        out, size, "faults/s: jit_shown=%.0f (%.2f ms/s) jit_refused=%.0f (%.2f ms/s) host=%.0f (%.2f ms/s) ", per_s(0), per_s(1) / 1e6,
        per_s(6), per_s(7) / 1e6, per_s(2), per_s(3) / 1e6));
    std::memcpy(last, now, sizeof(last));
    if (used < size) eden_fastmem_path_report(out + used, size - used, 24);
}
// (EglantinePS5, measurement) The host-code window faults by site, thread and path so far
// (headless/fastmem_handler.cpp eden_window64_sites); empty without host faults.
void Window64Sites(char* out, std::size_t size) noexcept {
    if (size) out[0] = 0;
    unsigned long long f[6]{};
    if (eden_window64_faults == nullptr || eden_window64_sites == nullptr) return;
    eden_window64_faults(f);
    if (f[2]) eden_window64_sites(out, size, 40, 0);
}
Stats WindowStats() noexcept {
    std::uint64_t direct_reads = 0, direct_writes = 0;
    if (const auto* map = current_map.load()) {
        for (std::size_t page = 0; page < GuestPages; ++page) {
            direct_reads += !(map[page] & ReadBlocked);
            direct_writes += !(map[page] & WriteBlocked);
        }
    }
    return {counters.window, counters.mapped_pages, counters.aliased_chunks, direct_reads, direct_writes,
            counters.map_calls, counters.unmap_calls, counters.protect_calls,
            counters.kernel_calls, counters.kernel_ns, counters.failures};
}
} // namespace Eden::Fastmem

namespace Common {
// ponytail: backing plus, on request, the A32 fastmem window above. NCE is unavailable.
class HostMemory::Impl {
public:
    u8* base{};
    size_t size;
    std::unique_ptr<Window> window;
    std::unique_ptr<Window64> window64;
#ifndef PS5_NATIVE
    int fd = -1; // Host checks: a shared backing the window can alias.
#endif
    Impl(size_t requested, bool fastmem) : size(requested) {
#ifndef PS5_NATIVE
        if (fastmem) {
            fd = memfd_create("eden-backing", MFD_CLOEXEC);
            if (fd < 0 || ftruncate(fd, off_t(requested)) != 0)
                throw std::system_error(errno, std::generic_category(), "Backing file");
            void* mapped = mmap(nullptr, requested, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (mapped == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "Backing map");
            base = static_cast<u8*>(mapped);
        }
#endif
        // The fastmem window aliases the block by its place in direct memory: it is then one block.
        if (!base)
            base = static_cast<u8*>(fastmem ? AllocateGuestMemory(requested) : AllocateGuestMemoryWhereUsed(requested));
        if (!base) throw std::system_error(errno, std::generic_category(), "Backing allocation");
        if (!fastmem) return;
        window = std::make_unique<Window>();
#ifdef PS5_NATIVE
        const Window::Backing handle = DirectMemoryStart(base);
#else
        const Window::Backing handle = fd;
#endif
        if (!window->Create(base, handle)) window.reset();
    }
    ~Impl() {
        window.reset();
        // Its aliases go before the guest's memory does.
        window64_current.store(nullptr, std::memory_order_release);
        window64.reset();
#ifndef PS5_NATIVE
        if (fd >= 0) {
            if (munmap(base, size) != 0 || close(fd) != 0) std::abort();
            return;
        }
#endif
        FreeGuestMemory(base, size);
    }
};

#ifdef EDEN_HOST_MEMORY_BACKING_MODE
HostMemory::HostMemory(size_t size, size_t virtual_size_, BackingMode)
#else
HostMemory::HostMemory(size_t size, size_t virtual_size_)
#endif
    : backing_size(size),
      impl(std::make_unique<Impl>(size, virtual_size_ && Eden::Fastmem::Requested())),
      backing_base(impl->base) {
    if (impl->window) {
        virtual_base = impl->window->base;
        virtual_size = WindowBytes;
    }
    if (virtual_size_ && !virtual_base && Eden::Fastmem::RequestedA64()) {
        impl->window64 = std::make_unique<Window64>();
        if (impl->window64->Create()) {
            virtual_base = impl->window64->base;
            virtual_size = Window64Bytes;
            impl->window64->backing_base = reinterpret_cast<std::uintptr_t>(backing_base);
            window64_current.store(impl->window64.get(), std::memory_order_release);
            Eden::Fastmem::window64_fault.store(&Window64Fault, std::memory_order_release);
            Eden::Fastmem::window64_fault_strict.store(&Window64FaultStrict, std::memory_order_release);
            Eden::Fastmem::window64_redirect.store(&Window64Redirect, std::memory_order_release);
            Eden::Fastmem::window64_page.store(&Window64Page, std::memory_order_release);
            Eden::Fastmem::window64_note_written.store(&Window64NoteWritten, std::memory_order_release);
        } else {
            impl->window64.reset();
        }
        std::printf("EDEN_FASTMEM64 window=%p\n", static_cast<void*>(virtual_base));
        std::fflush(stdout);
    }
}
HostMemory::~HostMemory() = default;
HostMemory::HostMemory(HostMemory&& other) noexcept { *this = std::move(other); }
HostMemory& HostMemory::operator=(HostMemory&& other) noexcept {
    if (this != &other) {
        impl = std::move(other.impl);
        backing_size = std::exchange(other.backing_size, 0);
        backing_base = std::exchange(other.backing_base, nullptr);
        virtual_base = std::exchange(other.virtual_base, nullptr);
        virtual_size = std::exchange(other.virtual_size, 0);
    }
    return *this;
}
void HostMemory::ClearBackingRegion(size_t offset, size_t length, u32 fill) {
    if (offset > backing_size || length > backing_size - offset)
        throw std::out_of_range("Backing clear range");
    // A fill with zeroes leaves a slot that shows the zero block alone (memory_pages.cpp).
    if (length) ClearGuestMemory(backing_base + offset, offset, length, static_cast<int>(fill));
}
#if defined(EDEN_HOST_MEMORY_BACKING_MODE) || defined(EDEN_HOST_MEMORY_ZERO_TRACKING)
// PS5 clears unconditionally through its demand-backed guest-memory service.
// Upstream's skip-zero tracking is therefore unnecessary here.
void HostMemory::MarkUsed(size_t, size_t) {}
void HostMemory::MarkDirty(size_t, size_t) {}
void HostMemory::ForgetContents() {}
#endif
#ifdef EDEN_HOST_MEMORY_COLD_HINT
// Direct-memory backing cannot be paged out; retain its contents until the guest clears it.
void HostMemory::HintCold(size_t, size_t, std::optional<size_t>) const {}
#endif
// Eden asks for these while a page table uses VirtualBasePointer() as its fastmem arena. Without a window (the
// window is off on the console) there is no arena to change: the page table, which Eden has already updated, is what
// serves the guest's memory, so the request has nothing left to do. It used to be an error; a second-generation program made
// the session fail with it before it had started. The first one is written to the log.
static void NoWindow(const char* what) noexcept {
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) {
        std::fprintf(stderr, "EDEN_HOST_MEMORY %s without a fastmem window: ignored\n", what);
        std::fflush(stderr);
    }
}
void HostMemory::Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms, bool) {
    if (impl && impl->window64) return impl->window64->Map(virtual_offset, host_offset, length, Access(perms));
    if (!impl || !impl->window) return NoWindow("map");
    if (host_offset > backing_size || length > backing_size - host_offset)
        throw std::out_of_range("Backing map range");
    impl->window->Map(virtual_offset, host_offset, length, Access(perms));
}
void HostMemory::Unmap(size_t virtual_offset, size_t length, bool) {
    if (impl && impl->window64) return impl->window64->Unmap(virtual_offset, length);
    if (!impl || !impl->window) return NoWindow("unmap");
    impl->window->Unmap(virtual_offset, length);
}
bool HostMemory::Protect(size_t virtual_offset, size_t length, MemoryPermission perms) {
    if (impl && impl->window64) {
        impl->window64->Protect(virtual_offset, length, Access(perms));
        return true;
    }
    if (!impl || !impl->window) {
        NoWindow("protect");
        return true;
    }
    impl->window->Protect(virtual_offset, length, Access(perms));
    return true;
}
// The NVN direct renderer's second views of guest backing memory (upstream: mmap of the memfd).
// On the PS5 the guest memory service owns the backing as slots of direct memory: it maps their
// blocks once more and pins the slots (guest_memory_service.inc, GuestViewMap). There is no file.
int HostMemory::BackingFd() const noexcept {
    return -1;
}
u8* HostMemory::MapBackingView(size_t length, std::span<const BackingRun> runs) {
    std::vector<GuestViewRun> view_runs;
    view_runs.reserve(runs.size());
    for (const BackingRun& run : runs) {
        if (run.host_offset > backing_size || run.length > backing_size - run.host_offset) {
            std::fprintf(stderr, "EDEN_GUEST_VIEW refused: a run outside the backing (%#zx + %#zx)\n", run.host_offset, run.length);
            return nullptr;
        }
        view_runs.push_back({run.view_offset, reinterpret_cast<std::uintptr_t>(backing_base) + run.host_offset, run.length});
    }
    return GuestViewMap(length, view_runs.data(), view_runs.size());
}
void HostMemory::UnmapBackingView(u8* view, size_t length) {
    GuestViewUnmap(view, length);
}
// The direct renderer's virtual pools (upstream: Windows' alias regions; Linux maps the memfd).
// Declared for the console only (common/host_memory.h), so the host checks must not define them.
#ifdef __PROSPERO__
u8* HostMemory::ReserveAliasRegion(size_t length) {
    return GuestAliasReserve(length);
}
bool HostMemory::MapAlias(u8* address, size_t host_offset, size_t length) {
    if (host_offset > backing_size || length > backing_size - host_offset) return false;
    return GuestAliasMap(address, reinterpret_cast<std::uintptr_t>(backing_base) + host_offset, length);
}
void HostMemory::UnmapAlias(u8* address, size_t length) {
    GuestAliasUnmap(address, length);
}
void HostMemory::ReleaseAliasRegion(u8* region) {
    GuestAliasRelease(region);
}
#endif
// Upstream resets the fastmem mappings when a second-generation game's kernel is set up again
// (KernelCore: the guest RAM is destroyed after such a game and created again). With no window
// there is nothing mapped. EnableDirectMappedAddress is native-execution only (HAS_NCE) upstream
// and is not declared in this build.
void HostMemory::ResetVirtualMappings() {
    if (impl && (impl->window64 || impl->window)) {
        Unmap(0, virtual_size, false);
    }
}
} // namespace Common
